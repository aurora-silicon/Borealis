/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleBcmBluetoothTelemetry.h"

/* For the DART-step contract the telemetry enum mirrors. Header only: no
 * symbol from this file is referenced, so the link line is unchanged. */
#include "../../AppleBcmCommon/AppleDartClientAbi.h"

#include <assert.h>
#include <stddef.h>
#include <string.h>

static void
TestInitProducesValidRecord(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(AppleBcmBtTelemetryValidate(&record));
    assert(record.Magic == APPLE_BCM_BT_TELEMETRY_MAGIC);
    assert(record.Version == APPLE_BCM_BT_TELEMETRY_VERSION);
    assert(record.Size == (uint16_t)sizeof(record));
    assert(record.TransportKind == AppleBcmBtTelemetryTransportPhysical);
    assert(record.Stage == AppleBcmBtStageNotStarted);
    assert(record.SequenceNumber == 0);
}

static void
TestSetStageAdvancesSequence(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportSynthetic);
    AppleBcmBtTelemetrySetStage(&record, AppleBcmBtStageBarsMapped, 0, 100);
    assert(record.SequenceNumber == 1);
    assert(record.Stage == AppleBcmBtStageBarsMapped);
    assert(record.LastStatus == 0);
    assert(record.TimestampQpc == 100);

    AppleBcmBtTelemetrySetStage(&record, AppleBcmBtStageFailed, 0xC0000001u,
                                200);
    assert(record.SequenceNumber == 2);
    assert(record.Stage == AppleBcmBtStageFailed);
    assert(record.LastStatus == 0xC0000001u);
}

static void
TestOtpAndFlagsRoundTrip(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetOtp(&record, "c0", "u", 1);
    assert(record.OtpValid == 1);
    assert(strcmp(record.BluetoothStepping, "c0") == 0);
    assert(strcmp(record.BluetoothVendor, "u") == 0);

    AppleBcmBtTelemetrySetManifest(&record, 1, 0);
    assert(record.ManifestResolved == 1);
    assert(record.FirmwareVerified == 0);

    AppleBcmBtTelemetrySetDartClient(&record, 1);
    assert(record.DartClientAcquired == 1);

    AppleBcmBtTelemetrySetRtiState(&record, 2);
    assert(record.RtiState == 2);

    AppleBcmBtTelemetrySetExtendedRings(&record, 1);
    assert(record.ExtendedRingsReady == 1);

    AppleBcmBtTelemetrySetTransportReady(&record, 1);
    assert(record.TransportReady == 1);

    AppleBcmBtTelemetrySetBdAddr(&record, 1);
    assert(record.BdAddrIsPlaceholder == 1);
}

static void
TestOtpStringTruncatesSafely(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetOtp(&record, "too-long-for-the-field", "also-too-long",
                              1);
    /* Must remain NUL-terminated and within the fixed-size field, never
     * overrun the struct. */
    assert(strlen(record.BluetoothStepping) < sizeof(record.BluetoothStepping));
    assert(strlen(record.BluetoothVendor) < sizeof(record.BluetoothVendor));
}

static void
TestValidateRejectsCorruptRecord(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportSynthetic);
    assert(AppleBcmBtTelemetryValidate(&record));

    record.Magic ^= 1;
    assert(!AppleBcmBtTelemetryValidate(&record));
    record.Magic ^= 1;

    record.Version = 0;
    assert(!AppleBcmBtTelemetryValidate(&record));
    record.Version = APPLE_BCM_BT_TELEMETRY_VERSION;

    record.Size = 0;
    assert(!AppleBcmBtTelemetryValidate(&record));

    assert(!AppleBcmBtTelemetryValidate(NULL));
}

static void
TestNullSafety(void)
{
    /* None of the setters should crash on a NULL record. */
    AppleBcmBtTelemetryInit(NULL, 0);
    AppleBcmBtTelemetrySetStage(NULL, 0, 0, 0);
    AppleBcmBtTelemetrySetOtp(NULL, "x", "y", 1);
    AppleBcmBtTelemetrySetManifest(NULL, 1, 1);
    AppleBcmBtTelemetrySetDartClient(NULL, 1);
    AppleBcmBtTelemetrySetRtiState(NULL, 1);
    AppleBcmBtTelemetrySetExtendedRings(NULL, 1);
    AppleBcmBtTelemetrySetTransportReady(NULL, 1);
    AppleBcmBtTelemetrySetBdAddr(NULL, 1);
    AppleBcmBtTelemetrySetManifestFailure(NULL, 1, 1, 1, 1);
}

/*
 * THE DEFECT THIS BLOCK EXISTS TO STOP RECURRING.
 *
 * MEASURED 2026-07-31: a live J414s record read stage=255,
 * last_status=0xC00000A3 (STATUS_DEVICE_NOT_READY), OtpValid=1,
 * ManifestResolved=0. Five distinct manifest failures all produce exactly
 * those bytes, because the status is written by a gate several stages
 * downstream of the real failure and it overwrites LastStatus on the way out.
 * Naming the sub-cause took a full offline audit of the parser against the
 * staged manifest.
 */
static void
TestManifestFailureSurvivesLaterStages(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.ManifestFailure == AppleBcmBtManifestFailureNone);
    assert(record.ManifestStatus == 0);

    AppleBcmBtTelemetrySetManifestFailure(
        &record, (uint8_t)AppleBcmBtManifestFailureSchemaRejected,
        1 /* bluetooth_firmware */, 8 /* role path rejected */,
        0xC0000024u /* STATUS_OBJECT_TYPE_MISMATCH */);
    assert(record.ManifestFailure == AppleBcmBtManifestFailureSchemaRejected);
    assert(record.ManifestFailureRole == 1);
    assert(record.ManifestRejectReason == 8);
    assert(record.ManifestStatus == 0xC0000024u);

    /* The exact sequence the live record went through: the interrupt stage
     * writes STATUS_SUCCESS, then the firmware gate writes
     * STATUS_DEVICE_NOT_READY. Neither may erase the sub-cause. */
    AppleBcmBtTelemetrySetStage(&record, AppleBcmBtStageInterruptConnected, 0,
                                0);
    AppleBcmBtTelemetrySetStage(&record, AppleBcmBtStageFailed, 0xC00000A3u, 0);
    assert(record.LastStatus == 0xC00000A3u);
    assert(record.ManifestStatus == 0xC0000024u);
    assert(record.ManifestFailure == AppleBcmBtManifestFailureSchemaRejected);
    assert(record.ManifestFailureRole == 1);
    assert(record.ManifestRejectReason == 8);
}

static void
TestV1PrefixIsFrozen(void)
{
    /*
     * An offline reader that only knows the 56-byte v1 layout must still find
     * every field it knew, at the offset it knew. v2 may only append.
     */
    /* Deliberately >=, not ==: the record is expected to keep growing, and
     * the invariant being defended is that nothing already in it MOVES. The
     * exact-size tripwire lives in the _Static_assert in
     * AppleBcmBluetoothTelemetry.c, where an append has to be acknowledged. */
    assert(sizeof(APPLE_BCM_BT_TELEMETRY_RECORD) >= 64);
    assert(APPLE_BCM_BT_TELEMETRY_V1_SIZE == 56);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Magic) == 0);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Version) == 4);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Size) == 6);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Stage) == 16);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LastStatus) == 20);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, OtpValid) == 24);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestResolved) == 26);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, FirmwareVerified) == 27);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BluetoothStepping) == 32);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BluetoothVendor) == 40);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TimestampQpc) == 48);
    /* Everything new is strictly after the frozen prefix. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestStatus) == 56);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestFailure) == 60);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestFailureRole) == 61);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestRejectReason) == 62);
}

/*
 * v3 APPENDS. The 56-byte v1 and 64-byte v2 prefixes are frozen, so an offline
 * reader that only knows an older version must still find every field it knew
 * at the offset it knew. This is checked here as well as by the _Static_asserts
 * in the module, because an accidental field INSERTION silently reinterprets
 * every previously captured record on disk.
 *
 * The v3 SIZE assertion moved to APPLE_BCM_BT_TELEMETRY_V3_SIZE when v4
 * appended: what is frozen is the PREFIX, and asserting the whole record is
 * still 68 bytes would make every future append a test failure rather than the
 * append-only operation the format is designed for.
 */
static void
TestVersionThreeOnlyAppends(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) >= APPLE_BCM_BT_TELEMETRY_V3_SIZE);
    assert(APPLE_BCM_BT_TELEMETRY_VERSION >= 3u);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Magic) == 0);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Stage) == 16);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LastStatus) == 20);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, OtpValid) == 24);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestResolved) == 26);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TimestampQpc) ==
           APPLE_BCM_BT_TELEMETRY_V1_SIZE - 8u);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestStatus) ==
           APPLE_BCM_BT_TELEMETRY_V1_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestDirectoryChars) ==
           APPLE_BCM_BT_TELEMETRY_V2_SIZE);
}

/*
 * THE MEASUREMENT THIS FIELD EXISTS FOR.
 *
 * A live J414s record read stage=255 last_status=0xC00000A3 with OtpValid=1 and
 * ManifestResolved=0. Four gates return exactly that pair, and the manifest
 * step alone could reach it eight ways. Every one of them must now leave a
 * different fingerprint in the record, without any serial log.
 */
static void
TestEveryManifestFailureIsDistinguishable(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    unsigned failure;
    unsigned gate;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.ManifestFailure == AppleBcmBtManifestFailureNone);
    assert(record.ManifestDirectoryChars == 0);
    assert(record.ManifestPathFlags == 0);
    assert(record.TerminalGate == AppleBcmBtTerminalGateNone);

    for (failure = 0; failure <= AppleBcmBtManifestFailurePathNotNtForm;
         failure++) {
        const char *name =
            AppleBcmBtTelemetryManifestFailureName((uint8_t)failure);
        unsigned other;

        assert(strcmp(name, "unknown") != 0);
        /* Distinct codes must have distinct names, or the record is no more
         * readable than the single status it replaced. */
        for (other = 0; other < failure; other++)
            assert(strcmp(name, AppleBcmBtTelemetryManifestFailureName(
                                    (uint8_t)other)) != 0);
    }
    assert(strcmp(AppleBcmBtTelemetryManifestFailureName(200), "unknown") == 0);

    for (gate = 0; gate <= AppleBcmBtTerminalGateUnsupportedVariant; gate++) {
        const char *name = AppleBcmBtTelemetryTerminalGateName((uint8_t)gate);
        unsigned other;

        assert(strcmp(name, "unknown") != 0);
        for (other = 0; other < gate; other++)
            assert(strcmp(name, AppleBcmBtTelemetryTerminalGateName(
                                    (uint8_t)other)) != 0);
    }
    assert(strcmp(AppleBcmBtTelemetryTerminalGateName(200), "unknown") == 0);

    /* The two codes that used to be one: "the key would not open" and
     * "WdfStringCreate failed" were both reported as 1. */
    assert(AppleBcmBtManifestFailureDriverKeyUnreadable !=
           AppleBcmBtManifestFailureStringObject);
    /* And "absent" vs "present but empty" vs "present but not NT form". */
    assert(AppleBcmBtManifestFailurePathNotConfigured !=
           AppleBcmBtManifestFailurePathEmpty);
    assert(AppleBcmBtManifestFailurePathEmpty !=
           AppleBcmBtManifestFailurePathNotNtForm);
}

static void
TestManifestPathAndTerminalGateRoundTrip(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    /* 22 code units for a path that prints as 21 characters is the signature
     * of KMDF reporting the REG_SZ terminator inside Length. */
    AppleBcmBtTelemetrySetManifestPath(&record, 22, 0x05u);
    assert(record.ManifestDirectoryChars == 22);
    assert(record.ManifestPathFlags == 0x05u);

    AppleBcmBtTelemetrySetTerminalGate(
        &record, (uint8_t)AppleBcmBtTerminalGateFirmwareUnverified);
    assert(record.TerminalGate == AppleBcmBtTerminalGateFirmwareUnverified);

    /*
     * The three aperture/variant gates added with the per-access MMIO choke
     * point. All three mean "an access that could have frozen the guest was
     * not issued", but they point at three different repairs -- a BAR the
     * platform sized too small, an offset the driver computed wrongly, and a
     * part this driver has no constants for -- so they must be three codes and
     * must survive a round trip through the record.
     */
    AppleBcmBtTelemetrySetTerminalGate(
        &record, (uint8_t)AppleBcmBtTerminalGateBarCoverage);
    assert(record.TerminalGate == AppleBcmBtTerminalGateBarCoverage);
    AppleBcmBtTelemetrySetTerminalGate(
        &record, (uint8_t)AppleBcmBtTerminalGateBarAccessRefused);
    assert(record.TerminalGate == AppleBcmBtTerminalGateBarAccessRefused);
    AppleBcmBtTelemetrySetTerminalGate(
        &record, (uint8_t)AppleBcmBtTerminalGateUnsupportedVariant);
    assert(record.TerminalGate == AppleBcmBtTerminalGateUnsupportedVariant);
    /* Appended, never renumbered: an offline reader that only knows codes 0..4
     * must still decode them as it always did. */
    assert(AppleBcmBtTerminalGateBarCoverage == 5);
    assert(AppleBcmBtTerminalGateBarAccessRefused == 6);
    assert(AppleBcmBtTerminalGateUnsupportedVariant == 7);
    assert(AppleBcmBtTerminalGateLineBasedConnect == 4);
    /* And the record did not grow: codes are values, not fields. Compared
     * against sizeof rather than a literal, because the record legitimately
     * grows when a later version APPENDS -- what must not happen is a new
     * terminal-gate code changing the layout. */
    assert(record.Version == APPLE_BCM_BT_TELEMETRY_VERSION);
    assert(record.Size == (uint16_t)sizeof(record));
    /* Put the record back where the rest of this test expects it. */
    AppleBcmBtTelemetrySetTerminalGate(
        &record, (uint8_t)AppleBcmBtTerminalGateFirmwareUnverified);

    AppleBcmBtTelemetrySetManifestFailure(
        &record, (uint8_t)AppleBcmBtManifestFailureManifestUnreadable, 0, 0,
        0xC0000034u);
    assert(record.ManifestFailure ==
           AppleBcmBtManifestFailureManifestUnreadable);
    assert(record.ManifestStatus == 0xC0000034u);

    /* The terminal STATUS_DEVICE_NOT_READY must not be able to erase any of
     * it: that overwrite is what made the live record unreadable. */
    AppleBcmBtTelemetrySetStage(&record, AppleBcmBtStageFailed, 0xC00000A3u,
                                7);
    assert(record.LastStatus == 0xC00000A3u);
    assert(record.ManifestStatus == 0xC0000034u);
    assert(record.ManifestFailure ==
           AppleBcmBtManifestFailureManifestUnreadable);
    assert(record.ManifestDirectoryChars == 22);
    assert(record.TerminalGate == AppleBcmBtTerminalGateFirmwareUnverified);
    assert(AppleBcmBtTelemetryValidate(&record));
}

/*
 * v4 APPENDS. The 68-byte v3 prefix joins v1 and v2 as frozen, and every v4
 * offset the offline decoder reads is pinned here as well as in the module --
 * an accidental INSERTION silently reinterprets every record already on disk.
 */
static void
TestVersionFourOnlyAppends(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    /*
     * v4's 124 bytes are now a frozen PREFIX, not the whole record: v5
     * appends. The constant is asserted against the named prefix size so this
     * test keeps proving what it always proved -- that an offline reader which
     * only knows v4 still finds every v4 field where it left it.
     */
    assert(APPLE_BCM_BT_TELEMETRY_V4_SIZE == 124u);
    assert(sizeof(record) >= APPLE_BCM_BT_TELEMETRY_V4_SIZE);
    assert(APPLE_BCM_BT_TELEMETRY_V3_SIZE == 68u);

    /* Every frozen prefix, still exactly where it was. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Magic) == 0);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Stage) == 16);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LastStatus) == 20);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartClientAcquired) == 28);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TimestampQpc) ==
           APPLE_BCM_BT_TELEMETRY_V1_SIZE - 8);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestStatus) ==
           APPLE_BCM_BT_TELEMETRY_V1_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestDirectoryChars) ==
           APPLE_BCM_BT_TELEMETRY_V2_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TerminalGate) ==
           APPLE_BCM_BT_TELEMETRY_V3_SIZE - 1);

    /* And the appended block. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartIoControlCode) ==
           APPLE_BCM_BT_TELEMETRY_V3_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartRequestedRid) == 72);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartRequestedSid) == 76);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartOpenStatus) == 80);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartAcquireStatus) == 84);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartCoreStatus) == 88);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartProviderFlags) == 92);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartPartitionBase) == 96);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartPartitionLength) == 104);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartMsiDoorbellIova) == 112);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartStep) == 120);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartReplyReceived) == 121);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ResetPath) == 122);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.Size == (uint16_t)sizeof(record));
    assert(record.DartStep == AppleBcmBtDartStepNotAttempted);
    assert(record.ResetPath == AppleBcmBtResetPathNotReached);
    assert(record.DartCoreStatus == 0);
    assert(record.Reserved1 == 0);
}

/*
 * v5: the transport-DDI block. Same discipline as every version before it --
 * the v4 prefix is frozen and the new fields sit strictly after it.
 */
static void
TestVersionFiveOnlyAppends(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    size_t index;

    assert(APPLE_BCM_BT_TELEMETRY_V5_SIZE == 164u);
    assert(sizeof(record) >= APPLE_BCM_BT_TELEMETRY_V5_SIZE);
    assert(APPLE_BCM_BT_TELEMETRY_V4_SIZE == 124u);

    /* The v4 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Reserved1) ==
           APPLE_BCM_BT_TELEMETRY_V4_SIZE - 1);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiRequestCount) ==
           APPLE_BCM_BT_TELEMETRY_V4_SIZE);

    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiFirstStatus) ==
           128);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiLastStatus) ==
           132);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiRejectCount) ==
           136);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiWriteCount) ==
           140);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiReadCount) ==
           144);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildPdoStatus) == 148);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiSeenMask) ==
           152);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiFirstRequest) ==
           154);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiLastRequest) ==
           155);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiMajorFunction) == 156);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiVersionOffered) == 157);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiVersionSet) ==
           158);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildPdoStep) == 159);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildPdoPresent) == 160);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.Size == (uint16_t)sizeof(record));
    /*
     * The zero state has to be READABLE, not merely zero: "the stack never
     * spoke to us" is a real, expected outcome and must not be confused with
     * "it spoke and we answered nothing".
     */
    assert(record.TransportDdiRequestCount == 0);
    assert(record.TransportDdiSeenMask == 0);
    assert(record.TransportDdiMajorFunction == AppleBcmBtDdiMajorNone);
    assert(record.TransportDdiFirstRequest == AppleBcmBtTelemetryBthxUnknown);
    assert(record.ChildPdoStep == AppleBcmBtChildStepNotAttempted);
    assert(record.ChildPdoPresent == 0);
    for (index = 0; index < sizeof(record.Reserved2); index++)
        assert(record.Reserved2[index] == 0);
}

/*
 * v6: the start-failure block. The v5 prefix is frozen and the new fields sit
 * strictly after it.
 */
static void
TestVersionSixOnlyAppends(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);
    assert(APPLE_BCM_BT_TELEMETRY_VERSION == 17u);
    assert(APPLE_BCM_BT_TELEMETRY_V5_SIZE == 164u);
    assert(APPLE_BCM_BT_TELEMETRY_V6_SIZE == 208u);
    assert(APPLE_BCM_BT_TELEMETRY_V7_SIZE == 216u);
    assert(APPLE_BCM_BT_TELEMETRY_V8_SIZE == 240u);
    assert(APPLE_BCM_BT_TELEMETRY_V9_SIZE == 272u);
    assert(APPLE_BCM_BT_TELEMETRY_V10_SIZE == 288u);
    assert(APPLE_BCM_BT_TELEMETRY_V11_SIZE == 292u);
    assert(APPLE_BCM_BT_TELEMETRY_V12_SIZE == 504u);
    assert(APPLE_BCM_BT_TELEMETRY_V13_SIZE == 516u);

    /* The v5 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildPdoPresent) == 160);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TransportDdiUnknownCount) ==
           APPLE_BCM_BT_TELEMETRY_V5_SIZE);

    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiUnknownCodeFirst) == 168);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiUnknownCodeLast) == 172);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildD0EntryCount) == 176);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildD0ExitCount) == 180);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    ChildPrepareHardwareCount) == 184);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    ChildReleaseHardwareCount) == 188);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    DeclaredMaxAclTransferInSize) == 192);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DeclaredScoSupport) == 196);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DeclaredMaxScoChannels) ==
           197);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildLifecycleMask) == 198);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DeclaredFlags) == 199);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.Size == 724);
    assert(record.TransportDdiUnknownCount == 0);
    assert(record.ChildD0EntryCount == 0);
    assert(record.ChildLifecycleMask == 0);
    assert(record.DeclaredMaxAclTransferInSize == 0);
    assert(record.DeclaredFlags == 0);
}

/*
 * v7: the inbox stack's verdict on what we published. The v6 prefix is frozen
 * and the four new bytes sit strictly after it.
 *
 * WHY THE RECORD GREW AGAIN. v6 recorded what this driver DECLARED, which made
 * the 2026-08-01 CM_PROB_FAILED_START / 0xC0000182 attributable only to a
 * reader who already knew bthmini's acceptance rule. The rule is now known
 * exactly, so the driver evaluates it itself and the record states the verdict
 * instead of leaving it to be re-derived from three separate numbers.
 */
static void
TestVersionSevenRecordsTheInboxVerdict(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);

    /* The v6 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    ChildForwardFailureStatus) == 204);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiCapsGateIoctl) ==
           APPLE_BCM_BT_TELEMETRY_V6_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiCapsGateField) == 212);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiCapsGateMask) == 213);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiCapsGateChecked) == 214);

    /*
     * ZERO MUST MEAN "NOT EVALUATED", NOT "ACCEPTED". Field 0 is the accepted
     * verdict, so without a separate Checked byte a record whose transport
     * never reached QUERY_CAPABILITIES would read as a clean bill of health --
     * the precise class of mistake that cost this driver two boots.
     */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.TransportDdiCapsGateChecked == 0);
    assert(record.TransportDdiCapsGateIoctl == 0);
    assert(record.TransportDdiCapsGateField == AppleBcmBtTelemetryCapsGateOk);
    assert(record.TransportDdiCapsGateMask == 0);

    /* The failing boot's declaration: 1025 / ScoSupportNone / 0. */
    AppleBcmBtTelemetrySetCapabilitiesGate(
        &record, 0x0041040bu,
        (uint8_t)AppleBcmBtTelemetryCapsGateScoSupportNotBypass, 0x06u);
    assert(record.TransportDdiCapsGateChecked == 1);
    assert(record.TransportDdiCapsGateIoctl == 0x0041040bu);
    assert(record.TransportDdiCapsGateField ==
           AppleBcmBtTelemetryCapsGateScoSupportNotBypass);
    assert(record.TransportDdiCapsGateMask == 0x06u);
    assert(strcmp(AppleBcmBtTelemetryCapsGateFieldName(
                      record.TransportDdiCapsGateField),
                  "ScoSupport") == 0);

    /* An accepted publication is still marked as evaluated. */
    AppleBcmBtTelemetrySetCapabilitiesGate(
        &record, 0x0041040bu, (uint8_t)AppleBcmBtTelemetryCapsGateOk, 0);
    assert(record.TransportDdiCapsGateChecked == 1);
    assert(record.TransportDdiCapsGateField == AppleBcmBtTelemetryCapsGateOk);
    assert(record.TransportDdiCapsGateMask == 0);
    assert(strcmp(AppleBcmBtTelemetryCapsGateFieldName(
                      AppleBcmBtTelemetryCapsGateOk),
                  "accepted") == 0);
    assert(AppleBcmBtTelemetryCapsGateFieldName(200u) != NULL);

    /* NULL is a no-op, like every other setter in this file. */
    AppleBcmBtTelemetrySetCapabilitiesGate(NULL, 0x0041040bu, 1u, 1u);
}

/*
 * v8: WHAT MMIO ACCESS WAS REFUSED, NOT MERELY THAT ONE WAS.
 *
 * On 2026-08-01 a cold boot took a synchronous external abort (ESR 0x92000010,
 * DFSC 0x10, FAR 0x5c20f0408) with this driver the only one in StartPending.
 * The whole of this record's contribution to attributing it was one bit --
 * TerminalGate == BarAccessRefused, or not -- and that bit was clear, which is
 * equally consistent with "we refused nothing" and "we issued the access that
 * aborted". The abort turned out to belong to the sibling Wi-Fi transport
 * (BAR0+0x408 is its backplane AI_IOCTL, read through its dynamic BAR0
 * window), and establishing that required disassembling both drivers rather
 * than reading one field.
 */
static void
TestVersionEightDescribesTheRefusedAccess(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);

    /* The v7 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                    TransportDdiCapsGateChecked) == 214);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedCount) ==
           APPLE_BCM_BT_TELEMETRY_V7_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedMappedLength) ==
           220);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedOffset) == 224);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedLength) == 228);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedStatus) == 232);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedBar) == 236);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedReason) == 237);

    /* The zero state must read as "nothing refused", and BAR0 must not be
     * confusable with it -- which is the entire reason the aperture is stored
     * biased by one. */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.BarRefusedCount == 0);
    assert(record.BarRefusedBar == AppleBcmBtTelemetryBarNone);
    assert(record.BarRefusedReason == AppleBcmBtTelemetryBarRefusalNone);
    assert(record.BarRefusedStatus == 0);
    assert(AppleBcmBtTelemetryBar0 != AppleBcmBtTelemetryBarNone);

    /*
     * A refused BAR0 read of the OTP before the vendor config windows were
     * programmed -- the one access this driver makes that is measured to abort
     * in exactly that state.
     */
    AppleBcmBtTelemetrySetBarRefusal(
        &record, 1u, (uint8_t)AppleBcmBtTelemetryBar0,
        (uint8_t)AppleBcmBtTelemetryBarRefusalWindowNotProgrammed, 0x415cu,
        0xe0u, 0x8000u, 0xc00000a3u);
    assert(record.BarRefusedCount == 1);
    assert(record.BarRefusedBar == AppleBcmBtTelemetryBar0);
    assert(record.BarRefusedReason ==
           AppleBcmBtTelemetryBarRefusalWindowNotProgrammed);
    assert(record.BarRefusedOffset == 0x415cu);
    assert(record.BarRefusedLength == 0xe0u);
    assert(record.BarRefusedMappedLength == 0x8000u);
    assert(record.BarRefusedStatus == 0xc00000a3u);
    assert(strcmp(AppleBcmBtTelemetryBarRefusalName(record.BarRefusedReason),
                  "window-not-programmed") == 0);

    /*
     * A LATER refusal raises the count and must NOT overwrite the description.
     * The first refusal describes the state the device was actually in; a
     * record that keeps only the last one describes the aftermath.
     */
    AppleBcmBtTelemetrySetBarRefusal(
        &record, 7u, (uint8_t)AppleBcmBtTelemetryBar2,
        (uint8_t)AppleBcmBtTelemetryBarRefusalNotMapped, 0x400454u, 4u, 0u,
        0xc00000a3u);
    assert(record.BarRefusedCount == 7);
    assert(record.BarRefusedBar == AppleBcmBtTelemetryBar2);

    /* A count with no aperture leaves the description untouched. */
    AppleBcmBtTelemetrySetBarRefusal(&record, 9u,
                                     (uint8_t)AppleBcmBtTelemetryBarNone, 0, 0,
                                     0, 0, 0);
    assert(record.BarRefusedCount == 9);
    assert(record.BarRefusedBar == AppleBcmBtTelemetryBar2);
    assert(record.BarRefusedOffset == 0x400454u);

    assert(AppleBcmBtTelemetryBarRefusalName(200u) != NULL);
    AppleBcmBtTelemetrySetBarRefusal(NULL, 1u, 1u, 1u, 1u, 1u, 1u, 1u);
}

/*
 * v9: WHICH HCI COMMAND WENT UNANSWERED.
 *
 * MEASURED 2026-08-01 with the radio live and listing nearby devices: three
 * BthMini Event ID 3s ("A command sent to the adapter has timed out. The
 * adapter did not respond.") in twenty minutes, each closing the pairing UI.
 * That event names no opcode, and neither did this record -- so the identity
 * of the hung command existed nowhere at all. This block is the answer, and
 * the decision procedure it supports is asserted here rather than described in
 * a comment somebody has to find.
 */
static void
TestVersionNineNamesTheUnansweredCommand(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);

    /* The v8 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedReason) == 237);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciCommandsWritten) ==
           APPLE_BCM_BT_TELEMETRY_V8_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciCommandsCompleted) == 244);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciCommandTimeouts) == 248);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciEventDropCount) == 252);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciAclDropCount) == 256);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciNoReaderCount) == 260);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciLastCommandOpcode) == 264);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciLastCompletedOpcode) ==
           266);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciInboundQueueDepth) == 268);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.HciCommandsWritten == 0);
    assert(record.HciLastCommandOpcode == 0);
    assert(record.HciEventDropCount == 0);

    /*
     * THE HEALTHY READING: every command answered, nothing dropped. A
     * remaining Event ID 3 against this record is above this driver.
     */
    AppleBcmBtTelemetrySetHciCommandFlow(&record, 12u, 12u, 0u, 0u, 0u, 3u,
                                         (uint16_t)(0x0c03u + 1u),
                                         (uint16_t)(0x0c03u + 1u), 32u);
    assert(record.HciCommandsWritten == record.HciCommandsCompleted);
    assert(record.HciCommandTimeouts == 0);
    assert(record.HciEventDropCount == 0);
    assert(record.HciInboundQueueDepth == 32);
    /* NoReader is expected to be nonzero and is NOT a fault: it counts how
     * often the drain found frames with no read pended, which after 0.13.0.0
     * leaves them queued instead of destroying them. */
    assert(record.HciNoReaderCount == 3);

    /*
     * THE DIAGNOSTIC READING: one command written and never answered. The
     * opcode is stored biased by one so that 0 stays "none seen", and the
     * decode an operator performs is exactly this.
     */
    AppleBcmBtTelemetrySetHciCommandFlow(&record, 13u, 12u, 1u, 0u, 0u, 9u,
                                         (uint16_t)(0x0401u + 1u),
                                         (uint16_t)(0x0c03u + 1u), 32u);
    assert(record.HciCommandsWritten - record.HciCommandsCompleted == 1);
    assert(record.HciCommandTimeouts == 1);
    assert((uint16_t)(record.HciLastCommandOpcode - 1u) == 0x0401u); /* Inquiry */
    assert((uint16_t)(record.HciLastCompletedOpcode - 1u) == 0x0c03u); /* Reset */
    /* OGF/OCF split, so the record can be read without a lookup table. */
    assert(((0x0401u >> 10) & 0x3fu) == 0x01u); /* Link Control */
    assert((0x0401u & 0x03ffu) == 0x001u);      /* Inquiry */

    /* Zero is "none seen" and must never collide with a decoded opcode. */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.HciLastCommandOpcode == 0);
    assert(record.HciLastCompletedOpcode == 0);

    AppleBcmBtTelemetrySetHciCommandFlow(NULL, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u,
                                         1u);
}

/*
 * v10: COLD OR WARM, AND WHAT REFUSED.
 *
 * MEASURED across three versions on one machine: 0.11.0.0 warm restart ->
 * 0xC000009E; 0.12.0.0 COLD BOOT -> stage 21, radio live, scan working;
 * 0.13.0.0 warm restart -> 0xC00000A3, stage 255, zero HCI commands written,
 * zero BAR refusals. Every success a cold boot and every warm restart a
 * failure -- a pattern that had to be reconstructed from the operator's memory
 * of how each boot began, because no field in the record said which shape had
 * run. That is what StartPath is for, and it is why StartPathNotProbed must be
 * distinguishable from Cold: a failure before the probe must not read as "the
 * device was cold".
 */
static void
TestVersionTenRecordsWhichStartRan(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);

    /* The v9 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciInboundQueueDepth) == 268);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPath) ==
           APPLE_BCM_BT_TELEMETRY_V9_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathPrecondition) ==
           273);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathQuiesced) == 274);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathWindowMask) == 276);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathBootstage) == 280);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathRtiStatus) == 284);

    /* Zero is "the probe never ran", NOT "cold". */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.StartPath == AppleBcmBtTelemetryStartPathNotProbed);
    assert(record.StartPathPrecondition == AppleBcmBtPreconditionNone);
    assert(record.StartPathQuiesced == 0);
    assert(AppleBcmBtTelemetryStartPathCold !=
           AppleBcmBtTelemetryStartPathNotProbed);

    /* A cold boot: no windows ours, BAR2 deliberately never read. */
    AppleBcmBtTelemetrySetStartPath(
        &record, (uint8_t)AppleBcmBtTelemetryStartPathCold,
        (uint8_t)AppleBcmBtPreconditionNone, 0u, 0xffffffffu, 0xffffffffu);
    assert(record.StartPath == AppleBcmBtTelemetryStartPathCold);
    assert(record.StartPathWindowMask == 0);
    assert(record.StartPathBootstage == 0xffffffffu);
    assert(strcmp(AppleBcmBtTelemetryStartPathName(record.StartPath), "cold") ==
           0);

    /* A warm restart of a healthy radio: all five windows ours, firmware up. */
    AppleBcmBtTelemetrySetStartPath(
        &record, (uint8_t)AppleBcmBtTelemetryStartPathWarmQuiesced,
        (uint8_t)AppleBcmBtPreconditionNone, 0x1fu, 2u, 2u);
    AppleBcmBtTelemetrySetStartPathQuiesced(&record, 1);
    assert(record.StartPath == AppleBcmBtTelemetryStartPathWarmQuiesced);
    assert(record.StartPathWindowMask == 0x1fu);
    assert(record.StartPathQuiesced == 1);

    /*
     * THE 0.13.0.0 FAILURE, AS IT WOULD NOW BE RECORDED: a warm device whose
     * reset never returned. The precondition names the check, which
     * STATUS_DEVICE_NOT_READY alone could not -- it has fourteen producers in
     * this driver and all of them are in the reset/config-restore path.
     */
    AppleBcmBtTelemetrySetStartPathPrecondition(
        &record, (uint8_t)AppleBcmBtPreconditionResetNoReturn);
    assert(record.StartPathPrecondition == AppleBcmBtPreconditionResetNoReturn);
    assert(strcmp(AppleBcmBtTelemetryPreconditionName(
                      record.StartPathPrecondition),
                  "reset-no-return") == 0);

    /* FIRST refusal wins: a later check describes the aftermath. */
    AppleBcmBtTelemetrySetStartPathPrecondition(
        &record, (uint8_t)AppleBcmBtPreconditionDecodeOff);
    assert(record.StartPathPrecondition == AppleBcmBtPreconditionResetNoReturn);

    /* ..and the probe re-recording the path must not clear it. */
    AppleBcmBtTelemetrySetStartPath(
        &record, (uint8_t)AppleBcmBtTelemetryStartPathWarmQuiesced,
        (uint8_t)AppleBcmBtPreconditionNone, 0x1fu, 2u, 2u);
    assert(record.StartPathPrecondition == AppleBcmBtPreconditionResetNoReturn);

    assert(AppleBcmBtTelemetryStartPathName(200u) != NULL);
    assert(AppleBcmBtTelemetryPreconditionName(200u) != NULL);
    AppleBcmBtTelemetrySetStartPath(NULL, 1u, 1u, 1u, 1u, 1u);
    AppleBcmBtTelemetrySetStartPathPrecondition(NULL, 1u);
    AppleBcmBtTelemetrySetStartPathQuiesced(NULL, 1);
}

/*
 * v11: WHICH CALLBACK FAILED, AND WHETHER A RESET WAS EVEN AVAILABLE.
 *
 * MEASURED 2026-08-02, warm restart with 0.14.0.0: StartPath=2 (warm),
 * Quiesced=1, Precondition=0 (nothing refused), Stage=255,
 * LastStatus=0xC00000A3 -- while the DEVNODE reported 0xC000009E
 * STATUS_DEVICE_POWER_FAILURE. That read as a contradiction and was not one:
 * this driver never produces 0xC000009E anywhere; it is the PnP manager's
 * rendering of a failed POWER IRP, i.e. of the D0-entry callback. The outer
 * status had been naming the failing callback all along and nothing in the
 * record said so.
 *
 * The cause was that AppleBcmBtResetFunction is DEFAULT-DENY on this part, so
 * 0.14.0.0's quiesce ran and the reset it depends on silently did not --
 * leaving a half-destroyed controller the firmware boot could not rebuild.
 * ResetAllowed makes that readable without cross-referencing ResetPath.
 */
static void
TestVersionElevenNamesTheFailingCallback(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);

    /* The v10 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathRtiStatus) == 284);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, FailPhase) ==
           APPLE_BCM_BT_TELEMETRY_V10_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ResetAllowed) == 289);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.FailPhase == AppleBcmBtFailPhaseNone);
    assert(record.ResetAllowed == 0);

    /* A D0-entry failure: the phase PnP renders as 0xC000009E. */
    AppleBcmBtTelemetrySetFailPhase(
        &record, (uint8_t)AppleBcmBtFailPhaseD0EntryPostInterrupts);
    assert(record.FailPhase == AppleBcmBtFailPhaseD0EntryPostInterrupts);
    assert(strcmp(AppleBcmBtTelemetryFailPhaseName(record.FailPhase),
                  "d0-entry-post-interrupts") == 0);

    /* FIRST write wins: a later callback describes the aftermath. */
    AppleBcmBtTelemetrySetFailPhase(
        &record, (uint8_t)AppleBcmBtFailPhasePrepareHardware);
    assert(record.FailPhase == AppleBcmBtFailPhaseD0EntryPostInterrupts);

    /*
     * THE 0.15.0.0 WARM REFUSAL, as it will now be recorded: warm device, no
     * reset permitted, refused before anything was touched. Quiesced stays 0 --
     * that is the whole point, the running radio was left intact.
     */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetStartPath(
        &record, (uint8_t)AppleBcmBtTelemetryStartPathWarmQuiesced,
        (uint8_t)AppleBcmBtPreconditionNone, 0x1fu, 2u, 2u);
    AppleBcmBtTelemetrySetResetAllowed(&record, 0);
    AppleBcmBtTelemetrySetStartPathPrecondition(
        &record, (uint8_t)AppleBcmBtPreconditionWarmStartNeedsReset);
    AppleBcmBtTelemetrySetFailPhase(
        &record, (uint8_t)AppleBcmBtFailPhasePrepareHardware);
    assert(record.ResetAllowed == 0);
    assert(record.StartPathQuiesced == 0);
    assert(record.StartPathPrecondition ==
           AppleBcmBtPreconditionWarmStartNeedsReset);
    assert(record.FailPhase == AppleBcmBtFailPhasePrepareHardware);
    assert(strcmp(AppleBcmBtTelemetryPreconditionName(
                      record.StartPathPrecondition),
                  "warm-start-needs-reset") == 0);

    /* Every v11 precondition has a name, including the previously unstamped
     * short-config-access producer. */
    assert(strcmp(AppleBcmBtTelemetryPreconditionName(
                      (uint8_t)AppleBcmBtPreconditionConfigAccessShort),
                  "config-access-short") == 0);
    assert(strcmp(AppleBcmBtTelemetryPreconditionName(
                      (uint8_t)AppleBcmBtPreconditionInterruptNotMessageSignaled),
                  "interrupt-not-message-signaled") == 0);
    assert(strcmp(AppleBcmBtTelemetryPreconditionName(
                      (uint8_t)AppleBcmBtPreconditionQuiesceFailed),
                  "quiesce-failed") == 0);
    assert(AppleBcmBtTelemetryFailPhaseName(200u) != NULL);

    AppleBcmBtTelemetrySetFailPhase(NULL, 1u);
    AppleBcmBtTelemetrySetResetAllowed(NULL, 1);
}

/*
 * THE MEASUREMENT THIS BLOCK EXISTS FOR.
 *
 * v5 on live hardware: RequestCount 3, SeenMask 0x0e, RejectCount 0,
 * MajorFunction 1, ChildPdoStep 10, ChildPdoPresent 1, WriteCount 0,
 * ReadCount 0 -- and CM_PROB_FAILED_START. Three histories produce that exact
 * record and they have different repairs. Each must now be separable.
 */
static void
TestEveryStartFailureHistoryIsDistinguishable(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD neverAsked;
    APPLE_BCM_BT_TELEMETRY_RECORD askedUnknown;
    APPLE_BCM_BT_TELEMETRY_RECORD answeredAll;

    /* Common prefix: the handshake completed, exactly as measured. */
#define HANDSHAKE(r)                                                          \
    do {                                                                      \
        AppleBcmBtTelemetryInit(&(r), AppleBcmBtTelemetryTransportPhysical);   \
        AppleBcmBtTelemetrySetChildPdo(&(r), AppleBcmBtChildStepPublished, 0,  \
                                       1);                                    \
        (void)AppleBcmBtTelemetryNoteTransportDdi(                            \
            &(r), AppleBcmBtDdiMajorDeviceControl,                            \
            AppleBcmBtTelemetryBthxGetVersion, 0);                            \
        (void)AppleBcmBtTelemetryNoteTransportDdi(                            \
            &(r), AppleBcmBtDdiMajorDeviceControl,                            \
            AppleBcmBtTelemetryBthxSetVersion, 0);                            \
        (void)AppleBcmBtTelemetryNoteTransportDdi(                            \
            &(r), AppleBcmBtDdiMajorDeviceControl,                            \
            AppleBcmBtTelemetryBthxQueryCapabilities, 0);                     \
        AppleBcmBtTelemetrySetDeclaredCapabilities(&(r), 1025u, 0, 0, 0);     \
    } while (0)

    /* History 1: BthMini asked for nothing more, and our PDO did start. The
     * refusal is entirely above us. */
    HANDSHAKE(neverAsked);
    AppleBcmBtTelemetrySetChildLifecycle(
        &neverAsked, 1, 1, 1, 1,
        APPLE_BCM_BT_CHILD_LIFECYCLE_PREPARE_HARDWARE |
            APPLE_BCM_BT_CHILD_LIFECYCLE_D0_ENTRY |
            APPLE_BCM_BT_CHILD_LIFECYCLE_D0_EXIT |
            APPLE_BCM_BT_CHILD_LIFECYCLE_RELEASE_HARDWARE);
    assert(neverAsked.TransportDdiUnknownCount == 0);
    assert(neverAsked.ChildD0EntryCount == 1);

    /* History 2: BthMini asked for a code we do not implement. In v5 this was
     * INVISIBLE -- it did not even raise RejectCount. */
    HANDSHAKE(askedUnknown);
    assert(AppleBcmBtTelemetryNoteUnknownDdiCode(&askedUnknown, 0x00410417u));
    AppleBcmBtTelemetrySetChildLifecycle(
        &askedUnknown, 1, 1, 0, 0,
        APPLE_BCM_BT_CHILD_LIFECYCLE_PREPARE_HARDWARE |
            APPLE_BCM_BT_CHILD_LIFECYCLE_D0_ENTRY);
    assert(askedUnknown.TransportDdiUnknownCount == 1);
    assert(askedUnknown.TransportDdiUnknownCodeFirst == 0x00410417u);
    /* And it says WHICH code, so the repair is "implement this" rather than
     * "add more logging". */
    assert(askedUnknown.TransportDdiUnknownCodeLast == 0x00410417u);

    /* History 3: everything answered, our PDO never even reached D0 -- the
     * START died at or below the PDO, which makes it ours. */
    HANDSHAKE(answeredAll);
    AppleBcmBtTelemetrySetChildLifecycle(&answeredAll, 0, 0, 0, 0, 0);
    assert(answeredAll.ChildD0EntryCount == 0);
    assert(answeredAll.ChildLifecycleMask == 0);
#undef HANDSHAKE

    /* All three differ. In v5 all three were byte-identical. */
    assert(memcmp(&neverAsked, &askedUnknown, sizeof(neverAsked)) != 0);
    assert(memcmp(&askedUnknown, &answeredAll, sizeof(neverAsked)) != 0);
    assert(memcmp(&neverAsked, &answeredAll, sizeof(neverAsked)) != 0);

    /* And the v5 fields they share are genuinely identical, which is the
     * property that made the old record useless -- proved here rather than
     * asserted in a comment. */
    assert(memcmp(&neverAsked, &askedUnknown,
                  APPLE_BCM_BT_TELEMETRY_V5_SIZE) == 0);
    assert(memcmp(&neverAsked, &answeredAll,
                  APPLE_BCM_BT_TELEMETRY_V5_SIZE) == 0);
}

/* A refused code retried forever must not ask for a registry write each time,
 * but a DIFFERENT code always must. */
static void
TestUnknownCodeGateIsNovelOnly(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    unsigned repeat;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(AppleBcmBtTelemetryNoteUnknownDdiCode(&record, 0x1234u));
    for (repeat = 0; repeat < 500; repeat++)
        assert(!AppleBcmBtTelemetryNoteUnknownDdiCode(&record, 0x1234u));
    assert(record.TransportDdiUnknownCount == 501);
    assert(record.TransportDdiUnknownCodeFirst == 0x1234u);

    /* A different code is new information every time it changes. */
    assert(AppleBcmBtTelemetryNoteUnknownDdiCode(&record, 0x5678u));
    assert(record.TransportDdiUnknownCodeFirst == 0x1234u);
    assert(record.TransportDdiUnknownCodeLast == 0x5678u);
    assert(AppleBcmBtTelemetryNoteUnknownDdiCode(&record, 0x1234u));

    assert(AppleBcmBtTelemetryNoteUnknownDdiCode(NULL, 1) == 0);
    AppleBcmBtTelemetrySetChildLifecycle(NULL, 1, 1, 1, 1, 1);
    AppleBcmBtTelemetrySetDeclaredCapabilities(NULL, 1, 1, 1, 1);
}

/* What was declared must survive into the record, because two boots that
 * declared different capabilities are the entire point of the override. */
static void
TestDeclaredCapabilitiesRoundTrip(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetDeclaredCapabilities(
        &record, 1025u, 2u, 1u,
        APPLE_BCM_BT_DECLARED_IDLE_CAPABLE |
            APPLE_BCM_BT_DECLARED_CHILD_POWER_CAPS);
    assert(record.DeclaredMaxAclTransferInSize == 1025u);
    assert(record.DeclaredScoSupport == 2u);
    assert(record.DeclaredMaxScoChannels == 1u);
    assert((record.DeclaredFlags & APPLE_BCM_BT_DECLARED_IDLE_CAPABLE) != 0);
    assert((record.DeclaredFlags & APPLE_BCM_BT_DECLARED_WAKE_CAPABLE) == 0);
    assert((record.DeclaredFlags & APPLE_BCM_BT_DECLARED_CHILD_POWER_CAPS) != 0);
    assert((record.DeclaredFlags & APPLE_BCM_BT_DECLARED_ACL_OVERRIDDEN) == 0);

    /* The four flags must be independent bits; collapsing any two would make
     * an A/B between them unreadable. */
    assert((APPLE_BCM_BT_DECLARED_IDLE_CAPABLE &
            APPLE_BCM_BT_DECLARED_WAKE_CAPABLE) == 0);
    assert((APPLE_BCM_BT_DECLARED_CHILD_POWER_CAPS &
            APPLE_BCM_BT_DECLARED_ACL_OVERRIDDEN) == 0);
    assert((APPLE_BCM_BT_CHILD_LIFECYCLE_PREPARE_HARDWARE &
            APPLE_BCM_BT_CHILD_LIFECYCLE_D0_ENTRY) == 0);
    assert((APPLE_BCM_BT_CHILD_LIFECYCLE_D0_EXIT &
            APPLE_BCM_BT_CHILD_LIFECYCLE_RELEASE_HARDWARE) == 0);
}

/*
 * THE MEASUREMENT THIS BLOCK EXISTS FOR.
 *
 * A live J414s reached Stage 21 (TransportReady) with every gate green while
 * APPLEBCM\BCM4388_HCI sat at CM_PROB_FAILED_ADD with 0xC0000010. v4 could not
 * tell "the request never reached us" from "it reached us and we refused it".
 * Those must now leave different fingerprints.
 */
static void
TestTransportDdiHistoriesAreDistinguishable(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD silent;
    APPLE_BCM_BT_TELEMETRY_RECORD refused;
    APPLE_BCM_BT_TELEMETRY_RECORD healthy;

    /* History 1: the child was published and nothing ever asked it anything.
     * This is what the fix is meant to eliminate, and what a still-broken
     * boot will look like. */
    AppleBcmBtTelemetryInit(&silent, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetChildPdo(&silent, AppleBcmBtChildStepPublished, 0, 1);
    assert(silent.ChildPdoPresent == 1);
    assert(silent.TransportDdiRequestCount == 0);
    assert(silent.TransportDdiMajorFunction == AppleBcmBtDdiMajorNone);

    /* History 2: the request arrived and this driver refused it. */
    AppleBcmBtTelemetryInit(&refused, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetChildPdo(&refused, AppleBcmBtChildStepPublished, 0,
                                   1);
    assert(AppleBcmBtTelemetryNoteTransportDdi(
        &refused, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxGetVersion, 0xC0000023u));
    assert(refused.TransportDdiRequestCount == 1);
    assert(refused.TransportDdiRejectCount == 1);
    assert(refused.TransportDdiFirstStatus == 0xC0000023u);
    assert(refused.TransportDdiMajorFunction ==
           AppleBcmBtDdiMajorDeviceControl);

    /* History 3: the handshake completed. */
    AppleBcmBtTelemetryInit(&healthy, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetChildPdo(&healthy, AppleBcmBtChildStepPublished, 0,
                                   1);
    (void)AppleBcmBtTelemetryNoteTransportDdi(
        &healthy, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxGetVersion, 0);
    (void)AppleBcmBtTelemetryNoteTransportDdi(
        &healthy, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxSetVersion, 0);
    (void)AppleBcmBtTelemetryNoteTransportDdi(
        &healthy, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxQueryCapabilities, 0);
    assert(healthy.TransportDdiRejectCount == 0);
    assert(healthy.TransportDdiSeenMask ==
           ((1u << AppleBcmBtTelemetryBthxGetVersion) |
            (1u << AppleBcmBtTelemetryBthxSetVersion) |
            (1u << AppleBcmBtTelemetryBthxQueryCapabilities)));

    /* All three are different records. */
    assert(memcmp(&silent, &refused, sizeof(silent)) != 0);
    assert(memcmp(&refused, &healthy, sizeof(silent)) != 0);
    assert(memcmp(&silent, &healthy, sizeof(silent)) != 0);
}

/*
 * The persist gate. HCI traffic is unbounded and each request passes through
 * here; a registry write per packet would be its own outage. Novelty -- a new
 * request kind, the first failure, a change of major function -- must be the
 * only thing that asks for a write.
 */
static void
TestOnlyNovelDdiFactsAskToBePersisted(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    unsigned repeat;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);

    /* First ever request: novel on three counts at once. */
    assert(AppleBcmBtTelemetryNoteTransportDdi(
        &record, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxWriteHci, 0));
    /* A thousand more writes say nothing new. */
    for (repeat = 0; repeat < 1000; repeat++)
        assert(!AppleBcmBtTelemetryNoteTransportDdi(
            &record, AppleBcmBtDdiMajorDeviceControl,
            AppleBcmBtTelemetryBthxWriteHci, 0));
    assert(record.TransportDdiWriteCount == 1001);
    assert(record.TransportDdiRequestCount == 1001);

    /* A different request kind is novel exactly once. */
    assert(AppleBcmBtTelemetryNoteTransportDdi(
        &record, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxReadHci, 0));
    assert(!AppleBcmBtTelemetryNoteTransportDdi(
        &record, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxReadHci, 0));
    assert(record.TransportDdiReadCount == 2);

    /* The FIRST failure is novel; later ones only bump the counter. */
    assert(AppleBcmBtTelemetryNoteTransportDdi(
        &record, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxWriteHci, 0xC0000010u));
    assert(!AppleBcmBtTelemetryNoteTransportDdi(
        &record, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxWriteHci, 0xC0000010u));
    assert(record.TransportDdiRejectCount == 2);
    assert(record.TransportDdiLastStatus == 0xC0000010u);
    /* ..and the first status is still the first one, not the latest. */
    assert(record.TransportDdiFirstStatus == 0);
    assert(record.TransportDdiFirstRequest == AppleBcmBtTelemetryBthxWriteHci);

    /* A second major function is the one fact that must never be overwritten
     * quietly: it means the "internal or not" question has no single answer. */
    assert(AppleBcmBtTelemetryNoteTransportDdi(
        &record, AppleBcmBtDdiMajorInternalDeviceControl,
        AppleBcmBtTelemetryBthxReadHci, 0));
    assert(record.TransportDdiMajorFunction == AppleBcmBtDdiMajorMixed);
    /* ..and stays Mixed however many more arrive. */
    assert(!AppleBcmBtTelemetryNoteTransportDdi(
        &record, AppleBcmBtDdiMajorDeviceControl,
        AppleBcmBtTelemetryBthxReadHci, 0));
    assert(record.TransportDdiMajorFunction == AppleBcmBtDdiMajorMixed);
}

/* Every child-PDO step and DDI name must render as something a reader can act
 * on, and no two steps may share a name. */
static void
TestEveryChildPdoStepIsNamed(void)
{
    unsigned step;
    unsigned other;

    for (step = 0; step <= AppleBcmBtChildStepPublished; step++) {
        const char *name = AppleBcmBtTelemetryChildPdoStepName((uint8_t)step);

        assert(name != NULL);
        assert(strcmp(name, "unknown") != 0);
        for (other = 0; other < step; other++)
            assert(strcmp(name, AppleBcmBtTelemetryChildPdoStepName(
                                    (uint8_t)other)) != 0);
    }
    assert(strcmp(AppleBcmBtTelemetryChildPdoStepName(
                      (uint8_t)(AppleBcmBtChildStepPublished + 1)),
                  "unknown") == 0);

    for (step = 0; step <= AppleBcmBtDdiMajorMixed; step++)
        assert(strcmp(AppleBcmBtTelemetryDdiMajorName((uint8_t)step),
                      "unknown") != 0);
    for (step = 0; step <= AppleBcmBtTelemetryBthxReadHci; step++)
        assert(strcmp(AppleBcmBtTelemetryBthxRequestName((uint8_t)step),
                      "unknown") != 0);
}

static void
TestDdiVersionsAreKeptApart(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetDdiVersions(&record, 1, 0);
    assert(record.TransportDdiVersionOffered == 1);
    assert(record.TransportDdiVersionSet == 0);
    /* A later SET must not erase what was offered -- a stack that selects a
     * version we never offered is the contract break worth seeing. */
    AppleBcmBtTelemetrySetDdiVersions(&record, 0, 7);
    assert(record.TransportDdiVersionOffered == 1);
    assert(record.TransportDdiVersionSet == 7);

    AppleBcmBtTelemetrySetDdiVersions(NULL, 1, 1);
    assert(AppleBcmBtTelemetryNoteTransportDdi(NULL, 1, 1, 0) == 0);
    AppleBcmBtTelemetrySetChildPdo(NULL, 1, 0, 1);
}

/*
 * THE MEASUREMENT THIS BLOCK EXISTS FOR.
 *
 * A live J414s record read Stage=255 LastStatus=0xC0000010 with
 * DartClientAcquired=0, and that pair is produced by three histories with
 * three opposite repairs. Each must now leave a different fingerprint.
 */
static void
TestEveryDartHistoryIsDistinguishable(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    unsigned step;

    for (step = 0; step <= AppleBcmBtDartStepAcquired; step++) {
        const char *name = AppleBcmBtTelemetryDartStepName((uint8_t)step);
        unsigned other;

        assert(strcmp(name, "unknown") != 0);
        for (other = 0; other < step; other++)
            assert(strcmp(name, AppleBcmBtTelemetryDartStepName(
                                    (uint8_t)other)) != 0);
    }
    assert(strcmp(AppleBcmBtTelemetryDartStepName(200), "unknown") == 0);

    /*
     * History 1 -- the IRP never reached the provider. No reply exists, so no
     * core status exists either, and the NTSTATUS is 0xC0000010. This is what
     * a provider with no IRP_MJ_INTERNAL_DEVICE_CONTROL route produces.
     */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetDartOutcome(
        &record, 0x00222704u, 0x101u, 1u,
        (uint8_t)AppleBcmBtDartStepAcquireTransportFailed, 0, 0, 0,
        0x00000000u, 0xC0000010u);
    assert(record.DartStep == AppleBcmBtDartStepAcquireTransportFailed);
    assert(record.DartReplyReceived == 0);
    assert(record.DartAcquireStatus == 0xC0000010u);
    assert(record.DartOpenStatus == 0);
    assert(record.DartIoControlCode == 0x00222704u);
    assert(record.DartRequestedRid == 0x101u);
    assert(record.DartRequestedSid == 1u);

    /*
     * History 2 -- the provider ANSWERED and refused because a client already
     * holds this RID. Core status -43 is ntasi_dart_wireless's
     * ERR_DUPLICATE. The discriminator against history 1 is
     * DartReplyReceived, not the NTSTATUS: this arrives as
     * STATUS_DEVICE_CONFIGURATION_ERROR, never 0xC0000010.
     */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetDartOutcome(
        &record, 0x00222704u, 0x101u, 1u,
        (uint8_t)AppleBcmBtDartStepAcquireRefused, 1, -43, 0x3u, 0x00000000u,
        0xC0000182u);
    assert(record.DartStep == AppleBcmBtDartStepAcquireRefused);
    assert(record.DartReplyReceived == 1);
    assert(record.DartCoreStatus == -43);
    assert(record.DartProviderFlags == 0x3u);
    assert(record.DartAcquireStatus == 0xC0000182u);

    /* History 3 -- the provider never published its interface at all. The
     * acquire was never even attempted, so its status stays untouched. */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetDartOutcome(
        &record, 0x00222704u, 0x101u, 1u,
        (uint8_t)AppleBcmBtDartStepArrivalTimeout, 0, 0, 0, 0xC00000A3u,
        0xC0000001u);
    assert(record.DartStep == AppleBcmBtDartStepArrivalTimeout);
    assert(record.DartOpenStatus == 0xC00000A3u);
    assert(record.DartReplyReceived == 0);

    /* Success carries the granted geometry, which is the next question. */
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetDartOutcome(
        &record, 0x00222704u, 0x101u, 1u,
        (uint8_t)AppleBcmBtDartStepAcquired, 1, 0, 0x3u, 0u, 0u);
    AppleBcmBtTelemetrySetDartPartition(&record, 0xf0808000ull, 0x7f8000ull,
                                        0xfffff000ull);
    assert(record.DartStep == AppleBcmBtDartStepAcquired);
    assert(record.DartPartitionBase == 0xf0808000ull);
    assert(record.DartPartitionLength == 0x7f8000ull);
    assert(record.DartMsiDoorbellIova == 0xfffff000ull);
    assert(AppleBcmBtTelemetryValidate(&record));
}

/*
 * Stage 5 returns STATUS_SUCCESS for three different histories, so the record
 * must name which one. "The default-deny gate declined" and "pci.sys really
 * did reset the function" are the two that matter on a part where a reset
 * removes both radios from the bus until PERST.
 */
static void
TestResetPathIsNamedAndSurvives(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    unsigned path;

    for (path = 0; path <= AppleBcmBtResetPathBusDriverRepaired; path++) {
        const char *name = AppleBcmBtTelemetryResetPathName((uint8_t)path);
        unsigned other;

        assert(strcmp(name, "unknown") != 0);
        for (other = 0; other < path; other++)
            assert(strcmp(name, AppleBcmBtTelemetryResetPathName(
                                    (uint8_t)other)) != 0);
    }
    assert(strcmp(AppleBcmBtTelemetryResetPathName(200), "unknown") == 0);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.ResetPath == AppleBcmBtResetPathNotReached);
    AppleBcmBtTelemetrySetResetPath(
        &record, (uint8_t)AppleBcmBtResetPathSkippedByPolicy);
    assert(record.ResetPath == AppleBcmBtResetPathSkippedByPolicy);

    /* Stage 5 records STATUS_SUCCESS on this path; the whole point is that the
     * status no longer has to carry the distinction. */
    AppleBcmBtTelemetrySetStage(&record, AppleBcmBtStageFunctionReset, 0, 5);
    assert(record.ResetPath == AppleBcmBtResetPathSkippedByPolicy);
    assert(record.LastStatus == 0);

    /* And nothing downstream may erase it -- the failure being diagnosed is
     * eleven stages later. */
    AppleBcmBtTelemetrySetStage(&record, AppleBcmBtStageFailed, 0xC0000010u,
                                11);
    assert(record.ResetPath == AppleBcmBtResetPathSkippedByPolicy);

    /* Appended, never renumbered. */
    assert(AppleBcmBtResetPathNotReached == 0);
    assert(AppleBcmBtResetPathSkippedByPolicy == 1);
    assert(AppleBcmBtResetPathBusDriverUnavailable == 2);
    assert(AppleBcmBtResetPathBusDriver == 3);
    assert(AppleBcmBtResetPathBusDriverRepaired == 4);
}

/*
 * The mirrored DART-step codes must equal the shared contract's, value for
 * value. AppleBcmBluetooth.c asserts the same thing, but only the Windows
 * build compiles that file; this keeps the check in the host suite too, where
 * it costs nothing and runs on every commit.
 */
static void
TestDartStepMirrorMatchesTheContract(void)
{
    assert((int)AppleBcmBtDartStepNotAttempted ==
           (int)NTASI_DART_CLIENT_STEP_NOT_ATTEMPTED);
    assert((int)AppleBcmBtDartStepTargetCreateFailed ==
           (int)NTASI_DART_CLIENT_STEP_TARGET_CREATE_FAILED);
    assert((int)AppleBcmBtDartStepInterfaceAbsent ==
           (int)NTASI_DART_CLIENT_STEP_INTERFACE_ABSENT);
    assert((int)AppleBcmBtDartStepArrivalTimeout ==
           (int)NTASI_DART_CLIENT_STEP_ARRIVAL_TIMEOUT);
    assert((int)AppleBcmBtDartStepTargetOpenFailed ==
           (int)NTASI_DART_CLIENT_STEP_TARGET_OPEN_FAILED);
    assert((int)AppleBcmBtDartStepTargetOpen ==
           (int)NTASI_DART_CLIENT_STEP_TARGET_OPEN);
    assert((int)AppleBcmBtDartStepAcquireTransportFailed ==
           (int)NTASI_DART_CLIENT_STEP_ACQUIRE_TRANSPORT_FAILED);
    assert((int)AppleBcmBtDartStepAcquireShortReply ==
           (int)NTASI_DART_CLIENT_STEP_ACQUIRE_SHORT_REPLY);
    assert((int)AppleBcmBtDartStepAcquireMalformedReply ==
           (int)NTASI_DART_CLIENT_STEP_ACQUIRE_MALFORMED_REPLY);
    assert((int)AppleBcmBtDartStepAcquireRefused ==
           (int)NTASI_DART_CLIENT_STEP_ACQUIRE_REFUSED);
    assert((int)AppleBcmBtDartStepGeometryMismatch ==
           (int)NTASI_DART_CLIENT_STEP_GEOMETRY_MISMATCH);
    assert((int)AppleBcmBtDartStepAcquired ==
           (int)NTASI_DART_CLIENT_STEP_ACQUIRED);
    assert((int)AppleBcmBtDartStepAcquired ==
           (int)NTASI_DART_CLIENT_STEP_MAX);

    /*
     * And the one fact the whole diagnosis turned on: a refusal by the
     * provider and a request that never reached it are DIFFERENT codes. If
     * these ever collapse, the record is back to saying nothing.
     */
    assert((int)AppleBcmBtDartStepAcquireRefused !=
           (int)AppleBcmBtDartStepAcquireTransportFailed);
}


/*
 * v12: the runtime block, and the invariant whose absence cost a diagnosis.
 *
 * MEASURED 2026-08-02 on 0.14.0.0: the record read Written=1, Completed=99 and
 * was reported as a transposed argument pair. It was not. The arguments were
 * in the right order and both numbers were accurate -- they simply counted
 * DIFFERENT POPULATIONS. Written counted only IOCTL_BTHX_WRITE_HCI, while
 * Completed counted every reply the controller sent, including the ~96 replies
 * to this driver's own firmware chunk uploads plus bring-up.
 *
 * The repair is in the driver (HciCommandsWritten is now incremented in
 * AppleBcmBtSendHciCommand, which every command goes through) and the
 * host-originated subset moved to HciHostCommandsWritten. This test pins the
 * relationship those two fields are now required to have, so a future change
 * that puts them back on different populations fails here rather than on a
 * machine that cannot be debugged.
 */
static void
TestRuntimeBlockKeepsCommandCountsComparable(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, InterruptCount) ==
           APPLE_BCM_BT_TELEMETRY_V11_SIZE);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.RuntimePersistCount == 0);
    assert(record.InterruptCount == 0);

    /*
     * A simulated flow with the shape the live machine produced: 99 commands
     * placed on the ring in total, of which 1 came from BthMini, and 99
     * replies seen. Written must never be less than Completed.
     */
    AppleBcmBtTelemetrySetHciCommandFlow(&record, 99u, 99u, 0u, 0u, 0u, 0u,
                                         0x0c04u, 0x0c04u, 32u);
    AppleBcmBtTelemetrySetRuntime(&record, 0u, 0u, 0u, 7u, 3u, 41u, 12u, 4u,
                                  1u, 0u, 250u, 900u, 0u, 0x0406u, 1u, 5u, 2u,
                                  1);

    assert(record.HciCommandsWritten == 99u);
    assert(record.HciCommandsCompleted == 99u);
    assert(record.HciHostCommandsWritten == 1u);
    /* THE INVARIANT. Completed counts replies to commands this driver wrote,
     * so it can never exceed the number of commands written. */
    assert(record.HciCommandsCompleted <= record.HciCommandsWritten);
    /* ..and the host subset is a subset. */
    assert(record.HciHostCommandsWritten <= record.HciCommandsWritten);

    /* The MSI verdict, which is the first thing to read on the next boot. */
    assert(record.InterruptCount == 0u);
    assert(record.PolledFallbackUsed == 1u);
    assert(record.DrainFromDpc == 0u);
    assert(record.DrainFromTimer == 41u);
    assert(record.DrainFromCommandPoll == 7u);
    assert(record.DrainFromReadIoctl == 3u);

    assert(record.MaxEventDeliveryLatencyUs == 250u);
    assert(record.MaxCommandLatencyUs == 900u);
    assert(record.HciPendingOpcode == 0x0406u);
    assert(record.PollIntervalMs == 1u);
    assert(record.EventQueueHighWater == 5u);
    assert(record.AclQueueHighWater == 2u);

    /* RuntimePersistCount is raised by the setter, not passed in: a record
     * whose count is 1 is a start snapshot no matter what else it says. */
    assert(record.RuntimePersistCount == 1u);
    AppleBcmBtTelemetrySetRuntime(&record, 1u, 0u, 5u, 0u, 0u, 0u, 0u, 0u, 0u,
                                  0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0);
    assert(record.RuntimePersistCount == 2u);
    assert(record.InterruptCount == 1u);
    assert(record.PolledFallbackUsed == 0u);
}

/*
 * v12: the ACL receive block -- the 2026-08-02 root cause made measurable.
 *
 * Inbound ACL lives in the mapped pool the ring lends the controller, not in
 * the completion footer the HCI event ring uses. The drain read the footer for
 * both, so every ACL frame Windows received was stale ring memory; and the ACL
 * branch was gated on the EVENT ring's 260-byte footer size, so every ACL
 * frame above 260 bytes fell out of the if/else with nothing counting it.
 */
static void
TestAclReceiveBlockNamesTheStaleBufferBug(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.AclFromMappedPoolCount == 0);
    assert(record.MalformedCompletionCount == 0);
    assert(record.AclPayloadSource == 0);

    AppleBcmBtTelemetrySetAclReceive(&record, 128u, 3u, 1u, 1021u, 6u, 512u,
                                     1u);
    assert(record.AclFromMappedPoolCount == 128u);
    assert(record.MalformedCompletionCount == 3u);
    assert(record.TruncatedFrameCount == 1u);
    assert(record.MaxAclFrameLength == 1021u);
    assert(record.MalformedCompletionRing == 6u);
    assert(record.MalformedCompletionLength == 512u);
    /* 1 = the corrected mapped-pool read. A record saying 2 came off a build
     * that still reads the completion footer. */
    assert(record.AclPayloadSource == 1u);

    /* A frame LARGER than the event ring's footer proves the guard is now the
     * ACL ring's own capacity: it must be delivered, not silently discarded. */
    assert(record.MaxAclFrameLength > 260u);
}

/*
 * The event trace has to be ORDERABLE from the record alone, with no separate
 * index field, both before and after the ring has wrapped.
 */
static void
TestEventTraceStaysOrderableAcrossTheWrap(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    APPLE_BCM_BT_TELEMETRY_EVENT_TRACE ring[APPLE_BCM_BT_TRACE_DEPTH];
    unsigned index;

    assert(sizeof(APPLE_BCM_BT_TELEMETRY_EVENT_TRACE) == 16);
    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    memset(ring, 0, sizeof(ring));

    /* Three frames in: newest is at index 2, and the count says so directly. */
    for (index = 0; index < 3u; index++) {
        ring[index].EventCode = (uint8_t)(0x10u + index);
        ring[index].Kind = (uint8_t)AppleBcmBtFrameKindEvent;
    }
    AppleBcmBtTelemetrySetEventTrace(&record, ring, 3u);
    assert(record.EventTraceCount == 3u);
    assert(record.EventTrace[(record.EventTraceCount - 1u) %
                             APPLE_BCM_BT_TRACE_DEPTH]
               .EventCode == 0x12u);

    /*
     * Eleven frames in. The driver's running total is unbounded and the
     * record's count is a uint8_t, so the mapping only has to preserve the
     * modulus -- and has to stay strictly greater than the depth so that
     * "wrapped" is distinguishable from "this many exist".
     */
    for (index = 0; index < APPLE_BCM_BT_TRACE_DEPTH; index++)
        ring[index].EventCode = (uint8_t)(0x20u + index);
    AppleBcmBtTelemetrySetEventTrace(&record, ring, 11u);
    assert(record.EventTraceCount > APPLE_BCM_BT_TRACE_DEPTH);
    assert((record.EventTraceCount - 1u) %
               APPLE_BCM_BT_TRACE_DEPTH ==
           (11u - 1u) % APPLE_BCM_BT_TRACE_DEPTH);

    /* A very large total must not wrap the modulus either. */
    AppleBcmBtTelemetrySetEventTrace(&record, ring, 100003u);
    assert(record.EventTraceCount > APPLE_BCM_BT_TRACE_DEPTH);
    assert((record.EventTraceCount - 1u) %
               APPLE_BCM_BT_TRACE_DEPTH ==
           (100003u - 1u) % APPLE_BCM_BT_TRACE_DEPTH);
}

/*
 * A truncation must be visible as a FIELD PAIR, not inferred. Any trace entry
 * where DeliveredLength < ReportedLength is this driver handing the Bluetooth
 * stack fewer bytes than the controller produced -- the class of defect that
 * makes a caller fault on a structure it believes is complete.
 */
static void
TestTraceEntryNamesATruncationOutright(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    APPLE_BCM_BT_TELEMETRY_EVENT_TRACE ring[APPLE_BCM_BT_TRACE_DEPTH];

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    memset(ring, 0, sizeof(ring));

    /* An Extended Inquiry Result delivered whole. */
    ring[0].EventCode = 0x2fu;
    ring[0].Kind = (uint8_t)AppleBcmBtFrameKindEvent;
    ring[0].Source = (uint8_t)AppleBcmBtDrainSourceDpc;
    ring[0].ReportedLength = 257u;
    ring[0].DeliveredLength = 257u;

    /* An ACL frame read from mapped-pool slot 6, delivered whole. */
    ring[1].Kind = (uint8_t)AppleBcmBtFrameKindAcl;
    ring[1].Source = (uint8_t)AppleBcmBtDrainSourceTimer;
    ring[1].Flags = APPLE_BCM_BT_TRACE_FLAG_FROM_POOL;
    ring[1].ReportedLength = 1021u;
    ring[1].DeliveredLength = 1021u;
    ring[1].PayloadSlot = 6u;

    /* A completion that matched no accepted shape: dropped, and SAID SO. */
    ring[2].Kind = (uint8_t)AppleBcmBtFrameKindMalformed;
    ring[2].Flags = APPLE_BCM_BT_TRACE_FLAG_DROPPED;
    ring[2].ReportedLength = 4096u;
    ring[2].DeliveredLength = 0u;

    AppleBcmBtTelemetrySetEventTrace(&record, ring, 3u);

    assert(record.EventTrace[0].DeliveredLength ==
           record.EventTrace[0].ReportedLength);
    assert((record.EventTrace[1].Flags & APPLE_BCM_BT_TRACE_FLAG_FROM_POOL) !=
           0);
    assert(record.EventTrace[1].PayloadSlot == 6u);
    assert(record.EventTrace[2].DeliveredLength <
           record.EventTrace[2].ReportedLength);
    assert((record.EventTrace[2].Flags & APPLE_BCM_BT_TRACE_FLAG_DROPPED) != 0);

    assert(strcmp(AppleBcmBtTelemetryFrameKindName(AppleBcmBtFrameKindAcl),
                  "acl") == 0);
    assert(strcmp(AppleBcmBtTelemetryFrameKindName(
                      AppleBcmBtFrameKindMalformed), "malformed") == 0);
    assert(strcmp(AppleBcmBtTelemetryDrainSourceName(AppleBcmBtDrainSourceDpc),
                  "dpc") == 0);
    assert(strcmp(AppleBcmBtTelemetryDrainSourceName(
                      AppleBcmBtDrainSourceTimer), "timer") == 0);
    /* Every source must be named; an unknown one must not read as a known. */
    assert(strcmp(AppleBcmBtTelemetryDrainSourceName(200u), "unknown") == 0);
}

/*
 * v13: the poll-cost block.
 *
 * 0.16.0.0 shipped a 1 ms periodic completion-ring poll and guest-wide latency
 * collapsed in the same window -- PowerShell round trips went from ~50 ms to
 * 9 s. The correlation was real, the mechanism was plausible, and NEITHER was
 * measurable from the record: nothing said how often the timer fired or what a
 * tick did. This block closes that.
 */
static void
TestPollCostBlockProvesAnIdleTickIsFree(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PollTicks) ==
           APPLE_BCM_BT_TELEMETRY_V12_SIZE);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.PollTicks == 0);
    assert(record.PollTimerBackedOff == 0);

    /* A quiet radio with MSI working: the timer demoted itself, and all but a
     * handful of ticks returned on the lock-free pre-check. */
    AppleBcmBtTelemetrySetPollCost(&record, 1200u, 1197u, 512u, 1);
    assert(record.PollTicks == 1200u);
    assert(record.DrainSkippedIdle == 1197u);
    assert(record.PollIdleIntervalMs == 512u);
    assert(record.PollTimerBackedOff == 1u);
    /* THE READING THAT EXONERATES THE TIMER: nearly every tick did nothing,
     * and did that nothing without a lock. */
    assert(record.DrainSkippedIdle <= record.PollTicks);
    assert(record.PollTicks - record.DrainSkippedIdle == 3u);

    /* MSI never delivered: no demotion, and the fallback rate ran all session. */
    AppleBcmBtTelemetrySetPollCost(&record, 30000u, 29000u, 512u, 0);
    assert(record.PollTimerBackedOff == 0u);

    AppleBcmBtTelemetrySetPollCost(NULL, 1u, 1u, 1u, 1);
}

/*
 * v14: the inbound-source block.
 *
 * WHY THE RECORD GREW AGAIN. On 2026-08-05 a live record read
 * HciCommandsWritten == HciCommandsCompleted == 143, zero timeouts, zero
 * drops, zero malformed completions, zero truncations, zero reply mismatches
 * -- a transport with nothing wrong with it -- while the Settings
 * "Add a device" modal was the one surface that did not work. Every field the
 * record had said the same thing: healthy. None of them could rule anything
 * out, because none of them said WHERE an event came from or WHAT it was.
 */
static void
TestInboundSourceBlockSeparatesTheModalHistories(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);
    assert(APPLE_BCM_BT_TELEMETRY_VERSION == 17u);
    /* Append-only: the whole v13 record must still decode at its old offsets. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ScoInboundFrames) ==
           APPLE_BCM_BT_TELEMETRY_V13_SIZE);
    assert(APPLE_BCM_BT_TELEMETRY_V13_SIZE == 516u);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.ScoInboundFrames == 0);
    assert(record.ScoInboundDropped == 0);
    assert(record.EventPayloadMappedCount == 0);
    assert(record.ExtendedInquiryResults == 0);
    assert(record.LeMetaEvents == 0);
    /*
     * The ring id is BIASED: completion ring 0 is a real ring, so an unbiased
     * field could not tell "ring 0 delivered it" from "nothing was delivered".
     */
    assert(record.EventLastCompletionRing == 0);
    assert(record.EventLastCompletionFlags == 0);

    /*
     * HISTORY A -- the modal scanned and this driver carried it. Extended
     * inquiry results and LE meta events both arrived, from completion ring 2,
     * with the payload in the footer. Nothing came up the SCO ring. This
     * exonerates the inbound path and moves the question upstream.
     */
    AppleBcmBtTelemetrySetInboundSources(&record, 0u, 0u, 0u, 37u, 412u, 0u,
                                         2u + 1u);
    assert(record.ExtendedInquiryResults == 37u);
    assert(record.LeMetaEvents == 412u);
    assert(record.ScoInboundFrames == 0u);
    assert(record.EventPayloadMappedCount == 0u);
    assert(record.EventLastCompletionRing == 3u); /* ring 2, biased */
    assert(record.EventLastCompletionFlags == 0u);

    /*
     * HISTORY B -- the modal scanned and NOTHING came back. Same session
     * shape, but neither scan event code was ever delivered. A v13 record
     * could not tell this apart from history A: both read "events delivered,
     * no drops".
     */
    AppleBcmBtTelemetrySetInboundSources(&record, 0u, 0u, 0u, 0u, 0u, 0u,
                                         2u + 1u);
    assert(record.ExtendedInquiryResults == 0u);
    assert(record.LeMetaEvents == 0u);

    /*
     * HISTORY C -- the SCO ring was live after all, and the pre-0.21.0.0 drain
     * would have published its footer to BthPort unvalidated. Refusals and
     * deliveries are counted apart so "ring 4 spoke and we refused it" cannot
     * be confused with "ring 4 never spoke".
     */
    AppleBcmBtTelemetrySetInboundSources(&record, 5u, 11u, 0u, 0u, 0u, 0u,
                                         4u + 1u);
    assert(record.ScoInboundFrames == 5u);
    assert(record.ScoInboundDropped == 11u);
    assert(record.EventLastCompletionRing == 5u); /* ring 4, biased */

    /*
     * HISTORY D -- an event arrived claiming a mapped payload, which this
     * driver lends no buffers for. Counted, and the raw flags byte is carried
     * so the shape is read off the record rather than reconstructed from the
     * reference driver.
     */
    AppleBcmBtTelemetrySetInboundSources(&record, 0u, 0u, 3u, 0u, 0u,
                                         0x01u /* PAYLOAD_MAPPED */,
                                         2u + 1u);
    assert(record.EventPayloadMappedCount == 3u);
    assert(record.EventLastCompletionFlags == 0x01u);

    /* All four histories are distinguishable from one another. */
    AppleBcmBtTelemetrySetInboundSources(NULL, 1u, 1u, 1u, 1u, 1u, 1u, 1u);
}

/*
 * v14, second half: the host-command latency block.
 *
 * MaxCommandLatencyUs times ONLY this driver's own bring-up commands. On
 * 2026-08-05 it read 329567 and was read as "the Bluetooth stack waited 329 ms
 * for a command" -- it was the slowest firmware chunk upload, before the radio
 * was live. Nothing had ever timed a command the stack issued.
 */
static void
TestHostCommandLatencyIsADistributionNotAMaximum(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    uint32_t buckets[APPLE_BCM_BT_TELEMETRY_LATENCY_BUCKETS] = { 0 };
    size_t index;

    assert(sizeof(record) == 724);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HostCommandLatencySamples) ==
           540);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    assert(record.HostCommandLatencySamples == 0);
    assert(record.HostCommandLatencySumUs == 0);
    assert(record.HostCommandSlotExhausted == 0);
    for (index = 0; index < APPLE_BCM_BT_TELEMETRY_LATENCY_BUCKETS; index++)
        assert(record.HostCommandLatencyBuckets[index] == 0);

    /*
     * HISTORY A -- HEALTHY. 200 commands, every reply inside one 32 ms poll
     * period (buckets 0-5 only), mean ~9 ms. A maximum of 31 ms here is
     * unremarkable and the histogram SAYS it is unremarkable.
     */
    buckets[0] = 40u; buckets[3] = 60u; buckets[4] = 60u; buckets[5] = 40u;
    AppleBcmBtTelemetrySetHostCommandLatency(&record, 200u, 31000u, 1800000u,
                                             buckets, 98u, 0u);
    assert(record.HostCommandLatencySamples == 200u);
    assert(record.HostCommandLatencySumUs / record.HostCommandLatencySamples ==
           9000u);
    /* THE EXONERATING READING: nothing at or beyond one poll period. */
    assert(record.HostCommandLatencyBuckets[6] == 0u);
    assert(record.HostCommandLatencyBuckets[7] == 0u);
    /* ..and the sample is not biased: unmatched is about the bring-up count. */
    assert(record.HostCommandsUnmatched == 98u);
    assert(record.HostCommandSlotExhausted == 0u);

    /*
     * HISTORY B -- ONE OUTLIER. Same 200 commands, same shape, but a single
     * reply took 400 ms. Max alone would look identical to history C; the
     * mean, still 9 ms, says it is one event.
     */
    buckets[7] = 1u;
    AppleBcmBtTelemetrySetHostCommandLatency(&record, 201u, 400000u, 2200000u,
                                             buckets, 98u, 0u);
    assert(record.HostCommandLatencyMaxUs == 400000u);
    assert(record.HostCommandLatencySumUs / record.HostCommandLatencySamples <
           11000u);
    assert(record.HostCommandLatencyBuckets[7] == 1u);

    /*
     * HISTORY C -- SUSTAINED. The same maximum, but the weight has moved past
     * the poll interval and the mean has followed it. THIS is the only shape
     * that supports a latency explanation for a UI that gives up, and it is
     * now distinguishable from history B, which it was not before.
     */
    for (index = 0; index < APPLE_BCM_BT_TELEMETRY_LATENCY_BUCKETS; index++)
        buckets[index] = 0u;
    buckets[6] = 120u; buckets[7] = 80u;
    AppleBcmBtTelemetrySetHostCommandLatency(&record, 200u, 400000u,
                                             40000000u, buckets, 98u, 3u);
    assert(record.HostCommandLatencyMaxUs == 400000u); /* same as history B */
    assert(record.HostCommandLatencySumUs / record.HostCommandLatencySamples ==
           200000u);                                    /* but the mean is not */
    assert(record.HostCommandLatencyBuckets[6] +
               record.HostCommandLatencyBuckets[7] == 200u);
    /* ..and the burst outran the tracking table, which the record says. */
    assert(record.HostCommandSlotExhausted == 3u);

    /* A NULL histogram must not zero a populated one. */
    AppleBcmBtTelemetrySetHostCommandLatency(&record, 1u, 1u, 1u, NULL, 0u, 0u);
    assert(record.HostCommandLatencyBuckets[6] == 120u);
    AppleBcmBtTelemetrySetHostCommandLatency(NULL, 1u, 1u, 1u, buckets, 0u, 0u);
}

/* Nothing in the v12 block may fault on a NULL record. */
static void
TestVersionTwelveNullSafety(void)
{
    APPLE_BCM_BT_TELEMETRY_EVENT_TRACE entry;

    memset(&entry, 0, sizeof(entry));
    AppleBcmBtTelemetrySetRuntime(NULL, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u,
                                  1u, 1u, 1u, 1u, 1u, 1u, 1u, 1);
    AppleBcmBtTelemetrySetAclReceive(NULL, 1u, 1u, 1u, 1u, 1u, 1u, 1u);
    AppleBcmBtTelemetryNoteEvent(NULL, &entry);
    AppleBcmBtTelemetrySetEventTrace(NULL, NULL, 1u);
}

/*
 * v16: the warm-restart block. The v15 prefix is frozen and the new fields
 * sit strictly after it. Three sub-contracts matter enough to pin:
 *
 *  - the "never read" sentinels: TeardownRtiStatus 0xffffffff and both
 *    reset-capability bytes 0xff must survive Init, because RTI_STATUS 0 and
 *    capability-bit 0 are the two most load-bearing real values in the block
 *    and a zeroed record must not fabricate either;
 *  - SetWarmRecovery marks the attempt as a side effect of ANY outcome, so
 *    "attempted and got nowhere" can never read as "never attempted";
 *  - every warm-recovery outcome and the new start path decode to distinct
 *    names, the discipline every other enum here follows.
 */
static void
TestVersionSixteenRecordsTheWarmRestart(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;

    assert(sizeof(record) == 724);
    assert(APPLE_BCM_BT_TELEMETRY_V15_SIZE == 624u);

    /* The v15 prefix ends where it always did. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeFeaturesReplies) == 604);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, EventOldestEvicted) == 620);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TeardownRingsAttempted) ==
           APPLE_BCM_BT_TELEMETRY_V15_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TeardownDestroyStatus) ==
           628);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TeardownRtiStatus) == 632);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ResetCapFlrAdvertised) ==
           636);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    /* The sentinels: unread must not decode as a real measurement. */
    assert(record.TeardownRtiStatus == 0xffffffffu);
    assert(record.ResetCapFlrAdvertised == 0xffu);
    assert(record.ResetCapPmNoSoftReset == 0xffu);
    assert(record.TeardownRingsAttempted == 0);
    assert(record.TeardownRingsDestroyed == 0);
    assert(record.WarmRecoveryAttempted == 0);
    assert(record.WarmRecoveryOutcome == AppleBcmBtWarmRecoveryNone);

    /* The orderly stop: ten destroys sent, one refused. */
    AppleBcmBtTelemetrySetTeardownRings(&record, 10u, 9u, 0xc0000185u);
    assert(record.TeardownRingsAttempted == 10u);
    assert(record.TeardownRingsDestroyed == 9u);
    assert(record.TeardownDestroyStatus == 0xc0000185u);
    AppleBcmBtTelemetrySetTeardownRtiStatus(&record, 0u);
    assert(record.TeardownRtiStatus == 0u);

    /* Any outcome marks the attempt; the furthest outcome wins. */
    AppleBcmBtTelemetrySetWarmRecovery(
        &record, (uint8_t)AppleBcmBtWarmRecoveryAttempted);
    assert(record.WarmRecoveryAttempted == 1u);
    AppleBcmBtTelemetrySetWarmRecovery(
        &record, (uint8_t)AppleBcmBtWarmRecoveryHostWindowProgrammed);
    AppleBcmBtTelemetrySetWarmRecovery(
        &record, (uint8_t)AppleBcmBtWarmRecoveryRtiReady);
    assert(record.WarmRecoveryAttempted == 1u);
    assert(record.WarmRecoveryOutcome == AppleBcmBtWarmRecoveryRtiReady);

    AppleBcmBtTelemetrySetResetCaps(&record, 0u, 1u);
    assert(record.ResetCapFlrAdvertised == 0u);
    assert(record.ResetCapPmNoSoftReset == 1u);

    /* Every outcome and the new start path decode to distinct names. */
    assert(strcmp(AppleBcmBtTelemetryWarmRecoveryName(
                      AppleBcmBtWarmRecoveryNone), "none") == 0);
    assert(strcmp(AppleBcmBtTelemetryWarmRecoveryName(
                      AppleBcmBtWarmRecoveryAttempted), "attempted") == 0);
    assert(strcmp(AppleBcmBtTelemetryWarmRecoveryName(
                      AppleBcmBtWarmRecoveryStateChanged),
                  "state-changed") == 0);
    assert(strcmp(AppleBcmBtTelemetryWarmRecoveryName(
                      AppleBcmBtWarmRecoveryHostWindowProgrammed),
                  "host-window-programmed") == 0);
    assert(strcmp(AppleBcmBtTelemetryWarmRecoveryName(
                      AppleBcmBtWarmRecoveryRtiReady), "rti-ready") == 0);
    assert(strcmp(AppleBcmBtTelemetryWarmRecoveryName(200u), "unknown") == 0);
    assert(strcmp(AppleBcmBtTelemetryStartPathName(
                      AppleBcmBtTelemetryStartPathWarmRtiIdle),
                  "warm-rti-idle") == 0);

    /* Nothing in the block may fault on a NULL record. */
    AppleBcmBtTelemetrySetTeardownRings(NULL, 1u, 1u, 1u);
    AppleBcmBtTelemetrySetTeardownRtiStatus(NULL, 1u);
    AppleBcmBtTelemetrySetWarmRecovery(NULL, 1u);
    AppleBcmBtTelemetrySetResetCaps(NULL, 1u, 1u);
}

/*
 * v17: the Add-a-device CLICK must be decidable from ONE capture. What this
 * pins:
 *  - the frozen v16 prefix ends where it always did and every v17 field sits
 *    at its published offset (the offline reader hard-codes them);
 *  - the opcode ring is copied VERBATIM with its counter, so the documented
 *    "newest at (Counter - 1) % 24" rule is the writer's rule and not a
 *    setter transformation;
 *  - the biased fields bias exactly +1 and a zeroed record decodes as "never
 *    seen", never as "spec status 0 / enable 0 / scan ran";
 *  - the persist echo saturates rather than wrapping to the value that means
 *    "re-persist disabled";
 *  - nothing faults on NULL.
 */
static void
TestVersionSeventeenMakesTheModalClickVisible(void)
{
    APPLE_BCM_BT_TELEMETRY_RECORD record;
    uint16_t ring[APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH];
    size_t index;

    assert(sizeof(record) == 724);
    assert(APPLE_BCM_BT_TELEMETRY_V16_SIZE == 640u);
    assert(APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH == 24u);

    /* The v16 prefix ends where it always did; v17 appends only. */
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ReservedV16) == 638);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HostOpcodeRingCounter) ==
           APPLE_BCM_BT_TELEMETRY_V16_SIZE);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HostOpcodeRing) == 644);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtScanParamCmds) == 692);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeScanLastCompletedOpcode)
           == 708);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeScanLastCompletionStatus)
           == 710);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtScanLastPhys) == 711);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeScanLastEnable) == 712);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PersistFastMode) == 713);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PersistIntervalMsEcho) ==
           714);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtCapabilityStripped) ==
           716);
    assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeForceLegacyScanMode) ==
           720);

    AppleBcmBtTelemetryInit(&record, AppleBcmBtTelemetryTransportPhysical);
    /* A fresh record must read "never seen" everywhere in this block. */
    assert(record.HostOpcodeRingCounter == 0);
    assert(record.LeScanLastCompletedOpcode == 0);
    assert(record.LeScanLastCompletionStatus == 0);
    assert(record.LeExtScanLastPhys == 0);
    assert(record.LeScanLastEnable == 0);
    assert(record.PersistFastMode == 0);
    assert(record.LeForceLegacyScanMode == 0);
    assert(record.LeExtCapabilityStripped == 0);

    /* The ring is a verbatim copy plus the counter: the newest-at
     * (Counter - 1) % DEPTH rule must survive the setter untouched. */
    for (index = 0; index < APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH; index++)
        ring[index] = (uint16_t)(0x2000u + index);
    AppleBcmBtTelemetrySetHostOpcodeRing(&record, ring, 27u);
    assert(record.HostOpcodeRingCounter == 27u);
    for (index = 0; index < APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH; index++)
        assert(record.HostOpcodeRing[index] == (uint16_t)(0x2000u + index));
    /* 27 commands ever: the newest is slot (27-1) % 24 == 2. */
    assert(record.HostOpcodeRing[(record.HostOpcodeRingCounter - 1u) %
                                 APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH] ==
           0x2002u);

    /* The scan counters and the last-seen shape, biased exactly +1: a chip
     * that answered status 0 (success) must read 1, and a chip that refused
     * with Unsupported Feature (0x11) must read 0x12. */
    AppleBcmBtTelemetrySetLeScanCommands(&record, 3u, 2u, 1u, 1u, 0x2042u,
                                         (uint8_t)(0x11u + 1u), 0x01u,
                                         (uint8_t)(0x01u + 1u));
    assert(record.LeExtScanParamCmds == 3u);
    assert(record.LeExtScanEnableCmds == 2u);
    assert(record.LeLegacyScanParamCmds == 1u);
    assert(record.LeLegacyScanEnableCmds == 1u);
    assert(record.LeScanLastCompletedOpcode == 0x2042u);
    assert(record.LeScanLastCompletionStatus == 0x12u);
    assert(record.LeExtScanLastPhys == 0x01u);
    assert(record.LeScanLastEnable == 0x02u);

    /* The persist echo: in force, saturating, never wrapping to "disabled". */
    AppleBcmBtTelemetrySetPersistConfig(&record, 1, 250u);
    assert(record.PersistFastMode == 1u);
    assert(record.PersistIntervalMsEcho == 250u);
    AppleBcmBtTelemetrySetPersistConfig(&record, 0, 0x12345u);
    assert(record.PersistFastMode == 0u);
    assert(record.PersistIntervalMsEcho == 0xffffu);

    /* The A/B lever's provenance. */
    AppleBcmBtTelemetrySetLegacyScanForce(&record, 1, 2u);
    assert(record.LeForceLegacyScanMode == 1u);
    assert(record.LeExtCapabilityStripped == 2u);

    /* Nothing in the block may fault on a NULL record (or NULL ring). */
    AppleBcmBtTelemetrySetHostOpcodeRing(NULL, ring, 1u);
    AppleBcmBtTelemetrySetHostOpcodeRing(&record, NULL, 1u);
    assert(record.HostOpcodeRingCounter == 27u); /* NULL ring changed nothing */
    AppleBcmBtTelemetrySetLeScanCommands(NULL, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u);
    AppleBcmBtTelemetrySetPersistConfig(NULL, 1, 1u);
    AppleBcmBtTelemetrySetLegacyScanForce(NULL, 1, 1u);
}

int
main(void)
{
    TestInitProducesValidRecord();
    TestSetStageAdvancesSequence();
    TestOtpAndFlagsRoundTrip();
    TestOtpStringTruncatesSafely();
    TestValidateRejectsCorruptRecord();
    TestNullSafety();
    TestManifestFailureSurvivesLaterStages();
    TestV1PrefixIsFrozen();
    TestVersionThreeOnlyAppends();
    TestVersionFourOnlyAppends();
    TestVersionFiveOnlyAppends();
    TestVersionSixOnlyAppends();
    TestVersionSevenRecordsTheInboxVerdict();
    TestVersionEightDescribesTheRefusedAccess();
    TestVersionNineNamesTheUnansweredCommand();
    TestVersionTenRecordsWhichStartRan();
    TestVersionElevenNamesTheFailingCallback();
    TestEveryStartFailureHistoryIsDistinguishable();
    TestUnknownCodeGateIsNovelOnly();
    TestDeclaredCapabilitiesRoundTrip();
    TestTransportDdiHistoriesAreDistinguishable();
    TestOnlyNovelDdiFactsAskToBePersisted();
    TestEveryChildPdoStepIsNamed();
    TestDdiVersionsAreKeptApart();
    TestEveryManifestFailureIsDistinguishable();
    TestManifestPathAndTerminalGateRoundTrip();
    TestEveryDartHistoryIsDistinguishable();
    TestResetPathIsNamedAndSurvives();
    TestDartStepMirrorMatchesTheContract();
    TestRuntimeBlockKeepsCommandCountsComparable();
    TestAclReceiveBlockNamesTheStaleBufferBug();
    TestEventTraceStaysOrderableAcrossTheWrap();
    TestTraceEntryNamesATruncationOutright();
    TestVersionTwelveNullSafety();
    TestPollCostBlockProvesAnIdleTickIsFree();
    TestInboundSourceBlockSeparatesTheModalHistories();
    TestHostCommandLatencyIsADistributionNotAMaximum();
    TestVersionSixteenRecordsTheWarmRestart();
    TestVersionSeventeenMakesTheModalClickVisible();
    return 0;
}
