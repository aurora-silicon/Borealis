/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleBcmBluetoothTelemetry.h"

#include <string.h>

static void
AppleBcmBtCopyBoundedString(char *Dest, size_t DestSize, const char *Src)
{
    size_t index;

    if (DestSize == 0)
        return;
    for (index = 0; index + 1 < DestSize && Src != NULL && Src[index] != '\0';
         index++)
        Dest[index] = Src[index];
    Dest[index] = '\0';
}

void
AppleBcmBtTelemetryInit(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                        uint32_t TransportKind)
{
    if (Record == NULL)
        return;
    memset(Record, 0, sizeof(*Record));
    Record->Magic = APPLE_BCM_BT_TELEMETRY_MAGIC;
    Record->Version = APPLE_BCM_BT_TELEMETRY_VERSION;
    Record->Size = (uint16_t)sizeof(*Record);
    Record->TransportKind = TransportKind;
    Record->Stage = AppleBcmBtStageNotStarted;
    /* "Never read" must not decode as a real value: RTI_STATUS 0 is the
     * measurement the whole warm-restart question turns on, and FLR/PM bits
     * of 0 are load-bearing capability facts. Same discipline as
     * StartPathBootstage/RtiStatus, which use 0xffffffff for "not read". */
    Record->TeardownRtiStatus = UINT32_MAX;
    Record->ResetCapFlrAdvertised = 0xffu;
    Record->ResetCapPmNoSoftReset = 0xffu;
}

void
AppleBcmBtTelemetrySetStage(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                            uint32_t Stage, uint32_t Status,
                            uint64_t TimestampQpc)
{
    if (Record == NULL)
        return;
    Record->SequenceNumber++;
    Record->Stage = Stage;
    Record->LastStatus = Status;
    Record->TimestampQpc = TimestampQpc;
}

void
AppleBcmBtTelemetrySetOtp(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                          const char *Stepping, const char *Vendor,
                          int Valid)
{
    if (Record == NULL)
        return;
    Record->OtpValid = Valid ? 1 : 0;
    AppleBcmBtCopyBoundedString(Record->BluetoothStepping,
                                sizeof(Record->BluetoothStepping), Stepping);
    AppleBcmBtCopyBoundedString(Record->BluetoothVendor,
                                sizeof(Record->BluetoothVendor), Vendor);
}

void
AppleBcmBtTelemetrySetManifest(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                               int Resolved, int FirmwareVerified)
{
    if (Record == NULL)
        return;
    Record->ManifestResolved = Resolved ? 1 : 0;
    Record->FirmwareVerified = FirmwareVerified ? 1 : 0;
}

void
AppleBcmBtTelemetrySetManifestFailure(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                      uint8_t Failure, uint8_t Role,
                                      uint8_t RejectReason, uint32_t Status)
{
    if (Record == NULL)
        return;
    Record->ManifestFailure = Failure;
    Record->ManifestFailureRole = Role;
    Record->ManifestRejectReason = RejectReason;
    Record->ManifestStatus = Status;
}

void
AppleBcmBtTelemetrySetManifestPath(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                   uint16_t Chars, uint8_t Flags)
{
    if (Record == NULL)
        return;
    Record->ManifestDirectoryChars = Chars;
    Record->ManifestPathFlags = Flags;
}

void
AppleBcmBtTelemetrySetTerminalGate(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                   uint8_t Gate)
{
    if (Record == NULL)
        return;
    Record->TerminalGate = Gate;
}

void
AppleBcmBtTelemetrySetResetPath(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                uint8_t Path)
{
    if (Record == NULL)
        return;
    Record->ResetPath = Path;
}

void
AppleBcmBtTelemetrySetDartOutcome(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                  uint32_t IoControlCode, uint32_t Rid,
                                  uint32_t Sid, uint8_t Step,
                                  int ReplyReceived, int32_t CoreStatus,
                                  uint32_t ProviderFlags, uint32_t OpenStatus,
                                  uint32_t AcquireStatus)
{
    if (Record == NULL)
        return;
    Record->DartIoControlCode = IoControlCode;
    Record->DartRequestedRid = Rid;
    Record->DartRequestedSid = Sid;
    Record->DartStep = Step;
    Record->DartReplyReceived = ReplyReceived ? 1 : 0;
    Record->DartCoreStatus = CoreStatus;
    Record->DartProviderFlags = ProviderFlags;
    Record->DartOpenStatus = OpenStatus;
    Record->DartAcquireStatus = AcquireStatus;
}

void
AppleBcmBtTelemetrySetDartPartition(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    uint64_t Base, uint64_t Length,
                                    uint64_t MsiDoorbellIova)
{
    if (Record == NULL)
        return;
    Record->DartPartitionBase = Base;
    Record->DartPartitionLength = Length;
    Record->DartMsiDoorbellIova = MsiDoorbellIova;
}

int
AppleBcmBtTelemetryNoteTransportDdi(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    uint8_t MajorFunction, uint8_t Request,
                                    uint32_t Status)
{
    uint16_t bit;
    int novel = 0;

    if (Record == NULL)
        return 0;

    bit = (uint16_t)(Request < 16 ? (1u << Request) : 0u);
    if (bit != 0 && (Record->TransportDdiSeenMask & bit) == 0) {
        Record->TransportDdiSeenMask |= bit;
        novel = 1;
    }

    if (Record->TransportDdiRequestCount == 0) {
        Record->TransportDdiFirstRequest = Request;
        Record->TransportDdiFirstStatus = Status;
        novel = 1;
    }
    if (Record->TransportDdiRequestCount != 0xffffffffu)
        Record->TransportDdiRequestCount++;
    Record->TransportDdiLastRequest = Request;
    Record->TransportDdiLastStatus = Status;

    /*
     * Mixed is derived, never passed in. Two different major functions
     * carrying the same DDI would mean the "internal versus not" question this
     * block exists to answer has no single answer, and that has to be visible
     * rather than overwritten by whichever request happened to arrive last.
     */
    if (Record->TransportDdiMajorFunction == AppleBcmBtDdiMajorNone) {
        Record->TransportDdiMajorFunction = MajorFunction;
        novel = 1;
    } else if (Record->TransportDdiMajorFunction != MajorFunction &&
               Record->TransportDdiMajorFunction != AppleBcmBtDdiMajorMixed) {
        Record->TransportDdiMajorFunction = AppleBcmBtDdiMajorMixed;
        novel = 1;
    }

    if ((Status & 0xc0000000u) == 0xc0000000u) {
        if (Record->TransportDdiRejectCount == 0)
            novel = 1;
        if (Record->TransportDdiRejectCount != 0xffffffffu)
            Record->TransportDdiRejectCount++;
    } else if (Request == AppleBcmBtTelemetryBthxWriteHci) {
        if (Record->TransportDdiWriteCount != 0xffffffffu)
            Record->TransportDdiWriteCount++;
    } else if (Request == AppleBcmBtTelemetryBthxReadHci) {
        if (Record->TransportDdiReadCount != 0xffffffffu)
            Record->TransportDdiReadCount++;
    }

    return novel;
}

int
AppleBcmBtTelemetryNoteUnknownDdiCode(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                      uint32_t IoControlCode)
{
    int novel = 0;

    if (Record == NULL)
        return 0;
    if (Record->TransportDdiUnknownCount == 0) {
        Record->TransportDdiUnknownCodeFirst = IoControlCode;
        novel = 1;
    } else if (Record->TransportDdiUnknownCodeLast != IoControlCode) {
        /* A DIFFERENT unrecognised code is new information; a repeat of the
         * same one is not, and BthMini retrying a refused request must not be
         * able to drive a registry write per attempt. */
        novel = 1;
    }
    Record->TransportDdiUnknownCodeLast = IoControlCode;
    if (Record->TransportDdiUnknownCount != 0xffffffffu)
        Record->TransportDdiUnknownCount++;
    return novel;
}

void
AppleBcmBtTelemetrySetChildLifecycle(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint32_t PrepareHardware, uint32_t D0Entry,
                                     uint32_t D0Exit, uint32_t ReleaseHardware,
                                     uint8_t Mask)
{
    if (Record == NULL)
        return;
    Record->ChildPrepareHardwareCount = PrepareHardware;
    Record->ChildD0EntryCount = D0Entry;
    Record->ChildD0ExitCount = D0Exit;
    Record->ChildReleaseHardwareCount = ReleaseHardware;
    Record->ChildLifecycleMask = Mask;
}

void
AppleBcmBtTelemetrySetDeclaredCapabilities(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t MaxAclTransferInSize,
    uint8_t ScoSupport, uint8_t MaxScoChannels, uint8_t Flags)
{
    if (Record == NULL)
        return;
    Record->DeclaredMaxAclTransferInSize = MaxAclTransferInSize;
    Record->DeclaredScoSupport = ScoSupport;
    Record->DeclaredMaxScoChannels = MaxScoChannels;
    Record->DeclaredFlags = Flags;
}

void
AppleBcmBtTelemetrySetCapabilitiesGate(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                       uint32_t IoControlCode, uint8_t Field,
                                       uint8_t Mask)
{
    if (Record == NULL)
        return;
    Record->TransportDdiCapsGateIoctl = IoControlCode;
    Record->TransportDdiCapsGateField = Field;
    Record->TransportDdiCapsGateMask = Mask;
    Record->TransportDdiCapsGateChecked = 1;
}

void
AppleBcmBtTelemetrySetBarRefusal(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                 uint32_t Count, uint8_t BiasedBar,
                                 uint8_t Reason, uint32_t Offset,
                                 uint32_t Length, uint32_t MappedLength,
                                 uint32_t Status)
{
    if (Record == NULL)
        return;
    Record->BarRefusedCount = Count;
    /* Count without a described access would be a record that says something
     * was refused and cannot say what; treat "no aperture" as "nothing to
     * describe" and leave the description fields alone. */
    if (BiasedBar == AppleBcmBtTelemetryBarNone)
        return;
    Record->BarRefusedBar = BiasedBar;
    Record->BarRefusedReason = Reason;
    Record->BarRefusedOffset = Offset;
    Record->BarRefusedLength = Length;
    Record->BarRefusedMappedLength = MappedLength;
    Record->BarRefusedStatus = Status;
}

void
AppleBcmBtTelemetrySetHciCommandFlow(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t Written,
    uint32_t Completed, uint32_t Timeouts, uint32_t EventDrops,
    uint32_t AclDrops, uint32_t NoReader, uint16_t BiasedLastCommandOpcode,
    uint16_t BiasedLastCompletedOpcode, uint16_t QueueDepth)
{
    if (Record == NULL)
        return;
    Record->HciCommandsWritten = Written;
    Record->HciCommandsCompleted = Completed;
    Record->HciCommandTimeouts = Timeouts;
    Record->HciEventDropCount = EventDrops;
    Record->HciAclDropCount = AclDrops;
    Record->HciNoReaderCount = NoReader;
    Record->HciLastCommandOpcode = BiasedLastCommandOpcode;
    Record->HciLastCompletedOpcode = BiasedLastCompletedOpcode;
    Record->HciInboundQueueDepth = QueueDepth;
}

void
AppleBcmBtTelemetrySetRuntime(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t Interrupts,
    uint32_t SpuriousInterrupts, uint32_t DrainDpc, uint32_t DrainCommandPoll,
    uint32_t DrainReadIoctl, uint32_t DrainTimer, uint32_t EventsDelivered,
    uint32_t AclDelivered, uint32_t HostCommandsWritten,
    uint32_t ReplyMismatches, uint32_t MaxEventLatencyUs,
    uint32_t MaxCommandLatencyUs, uint16_t BiasedLastMismatchOpcode,
    uint16_t BiasedPendingOpcode, uint16_t PollIntervalMs,
    uint16_t EventHighWater, uint16_t AclHighWater, int PolledFallbackUsed)
{
    if (Record == NULL)
        return;
    Record->InterruptCount = Interrupts;
    Record->SpuriousInterruptCount = SpuriousInterrupts;
    Record->DrainFromDpc = DrainDpc;
    Record->DrainFromCommandPoll = DrainCommandPoll;
    Record->DrainFromReadIoctl = DrainReadIoctl;
    Record->DrainFromTimer = DrainTimer;
    Record->InboundEventsDelivered = EventsDelivered;
    Record->InboundAclDelivered = AclDelivered;
    Record->HciHostCommandsWritten = HostCommandsWritten;
    Record->HciReplyMismatchCount = ReplyMismatches;
    Record->MaxEventDeliveryLatencyUs = MaxEventLatencyUs;
    Record->MaxCommandLatencyUs = MaxCommandLatencyUs;
    Record->HciLastMismatchOpcode = BiasedLastMismatchOpcode;
    Record->HciPendingOpcode = BiasedPendingOpcode;
    Record->PollIntervalMs = PollIntervalMs;
    Record->EventQueueHighWater = EventHighWater;
    Record->AclQueueHighWater = AclHighWater;
    Record->PolledFallbackUsed = PolledFallbackUsed ? 1u : 0u;
    /* Saturate rather than wrap: "this record has been refreshed at least
     * 4294967295 times" and "twice" must not decode to the same thing as
     * "once", which is the value that means "start snapshot only". */
    if (Record->RuntimePersistCount != 0xffffffffu)
        Record->RuntimePersistCount++;
}

void
AppleBcmBtTelemetrySetAclReceive(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                 uint32_t FromMappedPool, uint32_t Malformed,
                                 uint32_t Truncated,
                                 uint16_t MaxAclFrameLength,
                                 uint16_t MalformedRing,
                                 uint16_t MalformedLength,
                                 uint8_t PayloadSource)
{
    if (Record == NULL)
        return;
    Record->AclFromMappedPoolCount = FromMappedPool;
    Record->MalformedCompletionCount = Malformed;
    Record->TruncatedFrameCount = Truncated;
    Record->MaxAclFrameLength = MaxAclFrameLength;
    Record->MalformedCompletionRing = MalformedRing;
    Record->MalformedCompletionLength = MalformedLength;
    Record->AclPayloadSource = PayloadSource;
}

void
AppleBcmBtTelemetrySetEventTrace(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record,
    const APPLE_BCM_BT_TELEMETRY_EVENT_TRACE *Ring, uint32_t TotalCount)
{
    if (Record == NULL || Ring == NULL)
        return;
    memcpy(Record->EventTrace, Ring, sizeof(Record->EventTrace));
    if (TotalCount <= APPLE_BCM_BT_TRACE_DEPTH) {
        Record->EventTraceCount = (uint8_t)TotalCount;
        return;
    }
    /*
     * Saturated. Any value strictly greater than DEPTH means "the ring has
     * wrapped"; the residue is chosen so that (count - 1) % DEPTH picks the
     * same slot the driver last wrote, which is what makes the entries
     * orderable without shipping a separate index.
     */
    Record->EventTraceCount =
        (uint8_t)(APPLE_BCM_BT_TRACE_DEPTH + 1u +
                  ((TotalCount - 1u) %
                   APPLE_BCM_BT_TRACE_DEPTH));
}

void
AppleBcmBtTelemetrySetPollCost(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                               uint32_t Ticks, uint32_t SkippedIdle,
                               uint16_t IdleIntervalMs, int BackedOff)
{
    if (Record == NULL)
        return;
    Record->PollTicks = Ticks;
    Record->DrainSkippedIdle = SkippedIdle;
    Record->PollIdleIntervalMs = IdleIntervalMs;
    Record->PollTimerBackedOff = BackedOff ? 1u : 0u;
}

void
AppleBcmBtTelemetrySetInboundSources(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint32_t ScoInboundFrames,
                                     uint32_t ScoRefused,
                                     uint32_t PayloadMapped,
                                     uint32_t ExtendedInquiry, uint32_t LeMeta,
                                     uint8_t LastFlags, uint8_t LastRingBiased)
{
    if (Record == NULL)
        return;
    Record->ScoInboundFrames = ScoInboundFrames;
    Record->ScoInboundDropped = ScoRefused;
    Record->EventPayloadMappedCount = PayloadMapped;
    Record->ExtendedInquiryResults = ExtendedInquiry;
    Record->LeMetaEvents = LeMeta;
    Record->EventLastCompletionFlags = LastFlags;
    Record->EventLastCompletionRing = LastRingBiased;
}

void
AppleBcmBtTelemetrySetHostCommandLatency(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                         uint32_t Samples, uint32_t MaxUs,
                                         uint64_t SumUs,
                                         const uint32_t *Buckets,
                                         uint32_t Unmatched,
                                         uint32_t SlotExhausted)
{
    size_t index;

    if (Record == NULL)
        return;
    Record->HostCommandLatencySamples = Samples;
    Record->HostCommandLatencyMaxUs = MaxUs;
    Record->HostCommandLatencySumUs = SumUs;
    Record->HostCommandsUnmatched = Unmatched;
    Record->HostCommandSlotExhausted = SlotExhausted;
    if (Buckets == NULL)
        return;
    for (index = 0; index < APPLE_BCM_BT_TELEMETRY_LATENCY_BUCKETS; index++)
        Record->HostCommandLatencyBuckets[index] = Buckets[index];
}

void
AppleBcmBtTelemetrySetLeExtAdv(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                               uint32_t Reports, uint32_t PhyFixups)
{
    if (Record == NULL)
        return;
    Record->LeExtAdvReports = Reports;
    Record->LeExtAdvPhyFixups = PhyFixups;
}

void
AppleBcmBtTelemetrySetFeatureMasking(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint32_t LeFeaturesReplies,
                                     uint32_t LeCodedStripped,
                                     uint32_t LocalCommandsReplies,
                                     uint32_t MwsStripped,
                                     uint32_t OldestEvicted)
{
    if (Record == NULL)
        return;
    Record->LeFeaturesReplies = LeFeaturesReplies;
    Record->LeCodedPhyStripped = LeCodedStripped;
    Record->LocalCommandsReplies = LocalCommandsReplies;
    Record->MwsSupportStripped = MwsStripped;
    Record->EventOldestEvicted = OldestEvicted;
}

void
AppleBcmBtTelemetrySetHostOpcodeRing(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     const uint16_t *Ring, uint32_t Counter)
{
    if (Record == NULL || Ring == NULL)
        return;
    memcpy(Record->HostOpcodeRing, Ring, sizeof(Record->HostOpcodeRing));
    Record->HostOpcodeRingCounter = Counter;
}

void
AppleBcmBtTelemetrySetLeScanCommands(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint32_t ExtParams, uint32_t ExtEnable,
                                     uint32_t LegacyParams,
                                     uint32_t LegacyEnable,
                                     uint16_t LastCompletedOpcode,
                                     uint8_t LastStatusBiased,
                                     uint8_t LastExtPhys,
                                     uint8_t LastEnableBiased)
{
    if (Record == NULL)
        return;
    Record->LeExtScanParamCmds = ExtParams;
    Record->LeExtScanEnableCmds = ExtEnable;
    Record->LeLegacyScanParamCmds = LegacyParams;
    Record->LeLegacyScanEnableCmds = LegacyEnable;
    Record->LeScanLastCompletedOpcode = LastCompletedOpcode;
    Record->LeScanLastCompletionStatus = LastStatusBiased;
    Record->LeExtScanLastPhys = LastExtPhys;
    Record->LeScanLastEnable = LastEnableBiased;
}

void
AppleBcmBtTelemetrySetPersistConfig(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    int FastMode, uint32_t IntervalMs)
{
    if (Record == NULL)
        return;
    Record->PersistFastMode = FastMode ? 1u : 0u;
    /* Saturate rather than wrap: 0x10000 must not echo as 0, which would
     * decode as "re-persist disabled" -- the opposite of what is in force. */
    Record->PersistIntervalMsEcho =
        IntervalMs > 0xffffu ? (uint16_t)0xffffu : (uint16_t)IntervalMs;
}

void
AppleBcmBtTelemetrySetLegacyScanForce(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                      int Armed, uint32_t Stripped)
{
    if (Record == NULL)
        return;
    Record->LeForceLegacyScanMode = Armed ? 1u : 0u;
    Record->LeExtCapabilityStripped = Stripped;
}

const char *
AppleBcmBtTelemetryFrameKindName(uint8_t Kind)
{
    switch (Kind) {
    case AppleBcmBtFrameKindNone:
        return "none";
    case AppleBcmBtFrameKindEvent:
        return "event";
    case AppleBcmBtFrameKindAcl:
        return "acl";
    case AppleBcmBtFrameKindMalformed:
        return "malformed";
    default:
        return "unknown";
    }
}

void
AppleBcmBtTelemetryNoteEvent(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                             const APPLE_BCM_BT_TELEMETRY_EVENT_TRACE *Entry)
{
    uint32_t slot;

    if (Record == NULL || Entry == NULL)
        return;
    slot = Record->EventTraceCount %
           APPLE_BCM_BT_TRACE_DEPTH;
    Record->EventTrace[slot] = *Entry;
    /*
     * The count is a uint8_t and the depth is 8, so it must wrap on a MULTIPLE
     * OF THE DEPTH or the "newest is at (count - 1) % depth" rule breaks the
     * first time it rolls over. 248 is the largest multiple of 8 below 256;
     * wrapping to 8 (rather than 0) also keeps "saturated" distinguishable
     * from "never written".
     */
    if (Record->EventTraceCount >= 248u)
        Record->EventTraceCount = (uint8_t)(
            APPLE_BCM_BT_TRACE_DEPTH + 1u);
    else
        Record->EventTraceCount++;
}

const char *
AppleBcmBtTelemetryDrainSourceName(uint8_t Source)
{
    switch (Source) {
    case AppleBcmBtDrainSourceNone:
        return "none";
    case AppleBcmBtDrainSourceDpc:
        return "dpc";
    case AppleBcmBtDrainSourceCommandPoll:
        return "command-poll";
    case AppleBcmBtDrainSourceReadIoctl:
        return "read-ioctl";
    case AppleBcmBtDrainSourceTimer:
        return "timer";
    default:
        return "unknown";
    }
}

void
AppleBcmBtTelemetrySetStartPath(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                uint8_t Path, uint8_t Precondition,
                                uint32_t WindowMask, uint32_t Bootstage,
                                uint32_t RtiStatus)
{
    if (Record == NULL)
        return;
    Record->StartPath = Path;
    Record->StartPathWindowMask = WindowMask;
    Record->StartPathBootstage = Bootstage;
    Record->StartPathRtiStatus = RtiStatus;
    /* Never clears an already-recorded precondition: the probe runs first and
     * passes None, and the check that refuses runs later. */
    if (Precondition != AppleBcmBtPreconditionNone)
        Record->StartPathPrecondition = Precondition;
}

void
AppleBcmBtTelemetrySetStartPathPrecondition(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint8_t Precondition)
{
    if (Record == NULL)
        return;
    /* FIRST refusal wins. A later check failing because an earlier one already
     * left the device wrong describes the aftermath, not the cause. */
    if (Record->StartPathPrecondition == AppleBcmBtPreconditionNone)
        Record->StartPathPrecondition = Precondition;
}

void
AppleBcmBtTelemetrySetStartPathQuiesced(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                        int Quiesced)
{
    if (Record == NULL)
        return;
    Record->StartPathQuiesced = Quiesced ? 1u : 0u;
}

void
AppleBcmBtTelemetrySetFailPhase(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                uint8_t Phase)
{
    if (Record == NULL)
        return;
    /* FIRST write wins. A later callback failing because an earlier one left
     * the device wrong describes the aftermath, not the cause. */
    if (Record->FailPhase == AppleBcmBtFailPhaseNone)
        Record->FailPhase = Phase;
}

void
AppleBcmBtTelemetrySetResetAllowed(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                   int Allowed)
{
    if (Record == NULL)
        return;
    Record->ResetAllowed = Allowed ? 1u : 0u;
}

void
AppleBcmBtTelemetrySetTeardownRings(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    uint8_t Attempted, uint8_t Destroyed,
                                    uint32_t Status)
{
    if (Record == NULL)
        return;
    Record->TeardownRingsAttempted = Attempted;
    Record->TeardownRingsDestroyed = Destroyed;
    Record->TeardownDestroyStatus = Status;
}

void
AppleBcmBtTelemetrySetTeardownRtiStatus(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                        uint32_t RtiStatus)
{
    if (Record == NULL)
        return;
    Record->TeardownRtiStatus = RtiStatus;
}

void
AppleBcmBtTelemetrySetWarmRecovery(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                   uint8_t Outcome)
{
    if (Record == NULL)
        return;
    /* Marking any outcome marks the attempt; outcomes are progress-ordered
     * and the caller reports them in order, so last write is furthest. */
    Record->WarmRecoveryAttempted = 1u;
    Record->WarmRecoveryOutcome = Outcome;
}

void
AppleBcmBtTelemetrySetResetCaps(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                uint8_t FlrAdvertised, uint8_t PmNoSoftReset)
{
    if (Record == NULL)
        return;
    Record->ResetCapFlrAdvertised = FlrAdvertised;
    Record->ResetCapPmNoSoftReset = PmNoSoftReset;
}

const char *
AppleBcmBtTelemetryWarmRecoveryName(uint8_t Outcome)
{
    switch (Outcome) {
    case AppleBcmBtWarmRecoveryNone:
        return "none";
    case AppleBcmBtWarmRecoveryAttempted:
        return "attempted";
    case AppleBcmBtWarmRecoveryStateChanged:
        return "state-changed";
    case AppleBcmBtWarmRecoveryHostWindowProgrammed:
        return "host-window-programmed";
    case AppleBcmBtWarmRecoveryRtiReady:
        return "rti-ready";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryFailPhaseName(uint8_t Phase)
{
    switch (Phase) {
    case AppleBcmBtFailPhaseNone:
        return "none";
    case AppleBcmBtFailPhasePrepareHardware:
        return "prepare-hardware";
    case AppleBcmBtFailPhaseD0EntryPostInterrupts:
        return "d0-entry-post-interrupts";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryStartPathName(uint8_t Path)
{
    switch (Path) {
    case AppleBcmBtTelemetryStartPathNotProbed:
        return "not-probed";
    case AppleBcmBtTelemetryStartPathCold:
        return "cold";
    case AppleBcmBtTelemetryStartPathWarmQuiesced:
        return "warm-quiesced";
    case AppleBcmBtTelemetryStartPathWarmUnconfirmed:
        return "warm-unconfirmed";
    case AppleBcmBtTelemetryStartPathWarmRtiIdle:
        return "warm-rti-idle";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryPreconditionName(uint8_t Precondition)
{
    switch (Precondition) {
    case AppleBcmBtPreconditionNone:
        return "none";
    case AppleBcmBtPreconditionConfigAllOnes:
        return "config-all-ones";
    case AppleBcmBtPreconditionResetNoReturn:
        return "reset-no-return";
    case AppleBcmBtPreconditionDecodeNotRestored:
        return "decode-not-restored";
    case AppleBcmBtPreconditionBarMoved:
        return "bar-moved";
    case AppleBcmBtPreconditionDecodeOff:
        return "decode-off";
    case AppleBcmBtPreconditionDecodeRepairFailed:
        return "decode-repair-failed";
    case AppleBcmBtPreconditionWarmStartNeedsReset:
        return "warm-start-needs-reset";
    case AppleBcmBtPreconditionQuiesceFailed:
        return "quiesce-failed";
    case AppleBcmBtPreconditionConfigAccessShort:
        return "config-access-short";
    case AppleBcmBtPreconditionInterruptNotMessageSignaled:
        return "interrupt-not-message-signaled";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryBarRefusalName(uint8_t Reason)
{
    switch (Reason) {
    case AppleBcmBtTelemetryBarRefusalNone:
        return "none";
    case AppleBcmBtTelemetryBarRefusalNotMapped:
        return "not-mapped";
    case AppleBcmBtTelemetryBarRefusalOutOfAperture:
        return "out-of-aperture";
    case AppleBcmBtTelemetryBarRefusalWindowNotProgrammed:
        return "window-not-programmed";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryCapsGateFieldName(uint8_t Field)
{
    switch (Field) {
    case AppleBcmBtTelemetryCapsGateOk:
        return "accepted";
    case AppleBcmBtTelemetryCapsGateAclTransferInTooSmall:
        return "MaxAclTransferInSize";
    case AppleBcmBtTelemetryCapsGateScoSupportNotBypass:
        return "ScoSupport";
    case AppleBcmBtTelemetryCapsGateScoChannelsNotOne:
        return "MaxScoChannels";
    default:
        return "unknown";
    }
}

void
AppleBcmBtTelemetrySetDdiVersions(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                  uint8_t Offered, uint8_t Set)
{
    if (Record == NULL)
        return;
    if (Offered != 0)
        Record->TransportDdiVersionOffered = Offered;
    if (Set != 0)
        Record->TransportDdiVersionSet = Set;
}

void
AppleBcmBtTelemetrySetChildPdo(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                               uint8_t Step, uint32_t Status, int Present)
{
    if (Record == NULL)
        return;
    Record->ChildPdoStep = Step;
    Record->ChildPdoStatus = Status;
    Record->ChildPdoPresent = Present ? 1 : 0;
}

const char *
AppleBcmBtTelemetryBthxRequestName(uint8_t Request)
{
    switch (Request) {
    case AppleBcmBtTelemetryBthxUnknown:
        return "none/unknown";
    case AppleBcmBtTelemetryBthxGetVersion:
        return "IOCTL_BTHX_GET_VERSION";
    case AppleBcmBtTelemetryBthxSetVersion:
        return "IOCTL_BTHX_SET_VERSION";
    case AppleBcmBtTelemetryBthxQueryCapabilities:
        return "IOCTL_BTHX_QUERY_CAPABILITIES";
    case AppleBcmBtTelemetryBthxWriteHci:
        return "IOCTL_BTHX_WRITE_HCI";
    case AppleBcmBtTelemetryBthxReadHci:
        return "IOCTL_BTHX_READ_HCI";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryDdiMajorName(uint8_t MajorFunction)
{
    switch (MajorFunction) {
    case AppleBcmBtDdiMajorNone:
        return "none -- the Bluetooth stack never issued a BTHX request";
    case AppleBcmBtDdiMajorDeviceControl:
        return "IRP_MJ_DEVICE_CONTROL";
    case AppleBcmBtDdiMajorInternalDeviceControl:
        return "IRP_MJ_INTERNAL_DEVICE_CONTROL";
    case AppleBcmBtDdiMajorMixed:
        return "MIXED -- both majors were used; the routing cannot be one-sided";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryChildPdoStepName(uint8_t Step)
{
    switch (Step) {
    case AppleBcmBtChildStepNotAttempted:
        return "not-attempted";
    case AppleBcmBtChildStepInitAllocate:
        return "WdfPdoInitAllocate failed";
    case AppleBcmBtChildStepDeviceId:
        return "WdfPdoInitAssignDeviceID failed";
    case AppleBcmBtChildStepHardwareId:
        return "WdfPdoInitAddHardwareID failed";
    case AppleBcmBtChildStepCompatibleId:
        return "WdfPdoInitAddCompatibleID(MS_BTHX_BTHMINI) failed";
    case AppleBcmBtChildStepInstanceId:
        return "WdfPdoInitAssignInstanceID failed";
    case AppleBcmBtChildStepDeviceText:
        return "WdfPdoInitAddDeviceText failed";
    case AppleBcmBtChildStepDeviceCreate:
        return "WdfDeviceCreate failed";
    case AppleBcmBtChildStepQueueCreate:
        return "the child's BTHX default queue could not be created";
    case AppleBcmBtChildStepAddStaticChild:
        return "WdfFdoAddStaticChild failed";
    case AppleBcmBtChildStepPublished:
        return "published";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryResetPathName(uint8_t Path)
{
    switch (Path) {
    case AppleBcmBtResetPathNotReached:
        return "not-reached";
    case AppleBcmBtResetPathSkippedByPolicy:
        return "skipped: AllowFunctionLevelReset is not set (the default)";
    case AppleBcmBtResetPathBusDriverUnavailable:
        return "requested, but the bus driver's reset interface refused";
    case AppleBcmBtResetPathBusDriver:
        return "performed by pci.sys";
    case AppleBcmBtResetPathBusDriverRepaired:
        return "performed by pci.sys; configuration space repaired here";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryDartStepName(uint8_t Step)
{
    switch (Step) {
    case AppleBcmBtDartStepNotAttempted:
        return "not-attempted";
    case AppleBcmBtDartStepTargetCreateFailed:
        return "WdfIoTargetCreate failed";
    case AppleBcmBtDartStepInterfaceAbsent:
        return "no DART provider interface is published";
    case AppleBcmBtDartStepArrivalTimeout:
        return "no DART provider arrived within the bounded wait";
    case AppleBcmBtDartStepTargetOpenFailed:
        return "WdfIoTargetOpen on the published interface failed";
    case AppleBcmBtDartStepTargetOpen:
        return "target open; no request was sent";
    case AppleBcmBtDartStepAcquireTransportFailed:
        return "acquire IRP failed with NO reply -- with 0xC0000010 the "
               "provider has no IRP_MJ_INTERNAL_DEVICE_CONTROL route and its "
               "handler never ran; this is NOT a refusal";
    case AppleBcmBtDartStepAcquireShortReply:
        return "acquire reply was the wrong size";
    case AppleBcmBtDartStepAcquireMalformedReply:
        return "acquire reply failed structural validation";
    case AppleBcmBtDartStepAcquireRefused:
        return "the provider answered and REFUSED; DartCoreStatus says why";
    case AppleBcmBtDartStepGeometryMismatch:
        return "provider geometry disagrees with this build";
    case AppleBcmBtDartStepAcquired:
        return "acquired";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryManifestFailureName(uint8_t Failure)
{
    switch (Failure) {
    case AppleBcmBtManifestFailureNone:
        return "none";
    case AppleBcmBtManifestFailureDriverKeyUnreadable:
        return "the driver software key would not open";
    case AppleBcmBtManifestFailurePathNotConfigured:
        return "FirmwarePackagePath is absent";
    case AppleBcmBtManifestFailurePathTooLong:
        return "FirmwarePackagePath + \\manifest.json does not fit";
    case AppleBcmBtManifestFailureManifestUnreadable:
        return "manifest.json could not be opened or read";
    case AppleBcmBtManifestFailureSchemaRejected:
        return "manifest.json failed schema validation";
    case AppleBcmBtManifestFailureOtpMismatch:
        return "the manifest was captured from a different unit";
    case AppleBcmBtManifestFailureBlobUnreadable:
        return "a role's blob could not be opened or read";
    case AppleBcmBtManifestFailureBlobSha256:
        return "a role's blob failed its SHA-256 pin";
    case AppleBcmBtManifestFailureStringObject:
        return "WdfStringCreate failed";
    case AppleBcmBtManifestFailurePathEmpty:
        return "FirmwarePackagePath is present but empty";
    case AppleBcmBtManifestFailurePathNotNtForm:
        return "FirmwarePackagePath is not an NT object-manager path";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtTelemetryTerminalGateName(uint8_t Gate)
{
    switch (Gate) {
    case AppleBcmBtTerminalGateNone:
        return "-";
    case AppleBcmBtTerminalGateNoInterruptResource:
        return "no-interrupt-resource";
    case AppleBcmBtTerminalGateLineBasedResource:
        return "line-based-interrupt-resource";
    case AppleBcmBtTerminalGateFirmwareUnverified:
        return "firmware-unverified";
    case AppleBcmBtTerminalGateLineBasedConnect:
        return "line-based-interrupt-connect";
    case AppleBcmBtTerminalGateBarCoverage:
        return "bar-aperture-too-small";
    case AppleBcmBtTerminalGateBarAccessRefused:
        return "bar-access-out-of-aperture-refused";
    case AppleBcmBtTerminalGateUnsupportedVariant:
        return "unsupported-pci-variant";
    default:
        return "unknown";
    }
}

void
AppleBcmBtTelemetrySetDartClient(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                 int Acquired)
{
    if (Record == NULL)
        return;
    Record->DartClientAcquired = Acquired ? 1 : 0;
}

void
AppleBcmBtTelemetrySetRtiState(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                               uint8_t RtiState)
{
    if (Record == NULL)
        return;
    Record->RtiState = RtiState;
}

void
AppleBcmBtTelemetrySetExtendedRings(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    int Ready)
{
    if (Record == NULL)
        return;
    Record->ExtendedRingsReady = Ready ? 1 : 0;
}

void
AppleBcmBtTelemetrySetTransportReady(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     int Ready)
{
    if (Record == NULL)
        return;
    Record->TransportReady = Ready ? 1 : 0;
}

void
AppleBcmBtTelemetrySetBdAddr(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                             int IsPlaceholder)
{
    if (Record == NULL)
        return;
    Record->BdAddrIsPlaceholder = IsPlaceholder ? 1 : 0;
}

int
AppleBcmBtTelemetryValidate(const APPLE_BCM_BT_TELEMETRY_RECORD *Record)
{
    if (Record == NULL)
        return 0;
    if (Record->Magic != APPLE_BCM_BT_TELEMETRY_MAGIC)
        return 0;
    if (Record->Version != APPLE_BCM_BT_TELEMETRY_VERSION)
        return 0;
    if (Record->Size != (uint16_t)sizeof(*Record))
        return 0;
    return 1;
}

_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtAdvReports) == 596,
               "LeExtAdvReports moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtAdvPhyFixups) == 600,
               "LeExtAdvPhyFixups moved");
_Static_assert(sizeof(APPLE_BCM_BT_TELEMETRY_RECORD) == 724,
               "AppleBcmBluetooth telemetry record ABI changed");
/* v15 appends the two remaining BCM4388 quirk counters (LE Coded PHY and MWS
 * transport config) and the event-queue eviction counter after the frozen
 * 604-byte v14 prefix; every prior offset is unchanged and pinned above. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeFeaturesReplies) == 604,
               "v15 fields must be appended after the frozen v14 prefix");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeCodedPhyStripped) == 608,
               "LeCodedPhyStripped moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LocalCommandsReplies) ==
                   612, "LocalCommandsReplies moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, MwsSupportStripped) == 616,
               "MwsSupportStripped moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, EventOldestEvicted) == 620,
               "EventOldestEvicted moved");
/* v16 appends the warm-restart block (teardown ring destroys, the post-quiesce
 * RTI readback, the RTI-recovery attempt and the two reset-capability facts)
 * after the frozen 624-byte v15 prefix; every prior offset is unchanged and
 * pinned above. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TeardownRingsAttempted) ==
                   APPLE_BCM_BT_TELEMETRY_V15_SIZE,
               "v16 fields must be appended after the frozen v15 prefix");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TeardownRingsDestroyed)
                   == 625, "TeardownRingsDestroyed moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, WarmRecoveryAttempted)
                   == 626, "WarmRecoveryAttempted moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, WarmRecoveryOutcome) ==
                   627, "WarmRecoveryOutcome moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TeardownDestroyStatus)
                   == 628, "TeardownDestroyStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TeardownRtiStatus) ==
                   632, "TeardownRtiStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ResetCapFlrAdvertised)
                   == 636, "ResetCapFlrAdvertised moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ResetCapPmNoSoftReset)
                   == 637, "ResetCapPmNoSoftReset moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ReservedV16) == 638,
               "ReservedV16 moved");
/* v17 appends the click-visibility block (the host-opcode ring, the four LE
 * scan-command counters with the last-seen scan shape, the fast-persist echo
 * and the legacy-scan-force lever) after the frozen 640-byte v16 prefix;
 * every prior offset is unchanged and pinned above. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HostOpcodeRingCounter)
                   == APPLE_BCM_BT_TELEMETRY_V16_SIZE,
               "v17 fields must be appended after the frozen v16 prefix");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HostOpcodeRing) == 644,
               "HostOpcodeRing moved");
_Static_assert(sizeof(((APPLE_BCM_BT_TELEMETRY_RECORD *)0)->HostOpcodeRing) ==
                   2u * APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH,
               "HostOpcodeRing depth or stride changed");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtScanParamCmds) ==
                   692, "LeExtScanParamCmds moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtScanEnableCmds) ==
                   696, "LeExtScanEnableCmds moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeLegacyScanParamCmds)
                   == 700, "LeLegacyScanParamCmds moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeLegacyScanEnableCmds)
                   == 704, "LeLegacyScanEnableCmds moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        LeScanLastCompletedOpcode) == 708,
               "LeScanLastCompletedOpcode moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        LeScanLastCompletionStatus) == 710,
               "LeScanLastCompletionStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeExtScanLastPhys) ==
                   711, "LeExtScanLastPhys moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeScanLastEnable) ==
                   712, "LeScanLastEnable moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PersistFastMode) ==
                   713, "PersistFastMode moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PersistIntervalMsEcho)
                   == 714, "PersistIntervalMsEcho moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        LeExtCapabilityStripped) == 716,
               "LeExtCapabilityStripped moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeForceLegacyScanMode)
                   == 720, "LeForceLegacyScanMode moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ReservedV17) == 721,
               "ReservedV17 moved");
/* The v1 prefix is frozen: an offline reader that only knows v1 must still
 * find every field it knew at the offset it knew. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TimestampQpc) +
                       sizeof(uint64_t) ==
                   APPLE_BCM_BT_TELEMETRY_V1_SIZE,
               "the frozen v1 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ManifestStatus) ==
                   APPLE_BCM_BT_TELEMETRY_V1_SIZE,
               "v2 fields must be appended after the v1 prefix, never inserted");
/* And the v2 prefix in turn: v3 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Reserved0) +
                       sizeof(uint8_t) ==
                   APPLE_BCM_BT_TELEMETRY_V2_SIZE,
               "the frozen v2 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        ManifestDirectoryChars) ==
                   APPLE_BCM_BT_TELEMETRY_V2_SIZE,
               "v3 fields must be appended after the v2 prefix, never inserted");
/* And the v3 prefix in turn: v4 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TerminalGate) +
                       sizeof(uint8_t) ==
                   APPLE_BCM_BT_TELEMETRY_V3_SIZE,
               "the frozen v3 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartIoControlCode) ==
                   APPLE_BCM_BT_TELEMETRY_V3_SIZE,
               "v4 fields must be appended after the v3 prefix, never inserted");
/*
 * Every v4 offset the offline decoder reads, anchored here rather than trusted
 * to the compiler. the source-level contract, "Verify struct offsets, not headers".
 */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartRequestedRid) == 72,
               "DartRequestedRid moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartRequestedSid) == 76,
               "DartRequestedSid moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartOpenStatus) == 80,
               "DartOpenStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartAcquireStatus) == 84,
               "DartAcquireStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartCoreStatus) == 88,
               "DartCoreStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartProviderFlags) == 92,
               "DartProviderFlags moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartPartitionBase) == 96,
               "DartPartitionBase moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartPartitionLength) ==
                   104,
               "DartPartitionLength moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartMsiDoorbellIova) ==
                   112,
               "DartMsiDoorbellIova moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartStep) == 120,
               "DartStep moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DartReplyReceived) ==
                   121,
               "DartReplyReceived moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ResetPath) == 122,
               "ResetPath moved");
/* And the v4 prefix in turn: v5 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Reserved1) +
                       sizeof(uint8_t) ==
                   APPLE_BCM_BT_TELEMETRY_V4_SIZE,
               "the frozen v4 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiRequestCount) ==
                   APPLE_BCM_BT_TELEMETRY_V4_SIZE,
               "v5 fields must be appended after the v4 prefix, never inserted");
/*
 * Every v5 offset the offline decoder reads, anchored here rather than trusted
 * to the compiler. the source-level contract, "Verify struct offsets, not headers".
 */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiFirstStatus) == 128,
               "TransportDdiFirstStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiLastStatus) == 132,
               "TransportDdiLastStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiRejectCount) == 136,
               "TransportDdiRejectCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiWriteCount) == 140,
               "TransportDdiWriteCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiReadCount) == 144,
               "TransportDdiReadCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildPdoStatus) == 148,
               "ChildPdoStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiSeenMask) == 152,
               "TransportDdiSeenMask moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiFirstRequest) == 154,
               "TransportDdiFirstRequest moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiLastRequest) == 155,
               "TransportDdiLastRequest moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiMajorFunction) == 156,
               "TransportDdiMajorFunction moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiVersionOffered) == 157,
               "TransportDdiVersionOffered moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiVersionSet) == 158,
               "TransportDdiVersionSet moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildPdoStep) == 159,
               "ChildPdoStep moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildPdoPresent) == 160,
               "ChildPdoPresent moved");
/* And the v5 prefix in turn: v6 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Reserved2) +
                       sizeof(uint8_t) * 3 ==
                   APPLE_BCM_BT_TELEMETRY_V5_SIZE,
               "the frozen v5 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiUnknownCount) ==
                   APPLE_BCM_BT_TELEMETRY_V5_SIZE,
               "v6 fields must be appended after the v5 prefix, never inserted");
/* Every v6 offset the offline decoder reads, anchored here. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiUnknownCodeFirst) == 168,
               "TransportDdiUnknownCodeFirst moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiUnknownCodeLast) == 172,
               "TransportDdiUnknownCodeLast moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildD0EntryCount) ==
                   176,
               "ChildD0EntryCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildD0ExitCount) == 180,
               "ChildD0ExitCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        ChildPrepareHardwareCount) == 184,
               "ChildPrepareHardwareCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        ChildReleaseHardwareCount) == 188,
               "ChildReleaseHardwareCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        DeclaredMaxAclTransferInSize) == 192,
               "DeclaredMaxAclTransferInSize moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DeclaredScoSupport) ==
                   196,
               "DeclaredScoSupport moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DeclaredMaxScoChannels) ==
                   197,
               "DeclaredMaxScoChannels moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ChildLifecycleMask) ==
                   198,
               "ChildLifecycleMask moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DeclaredFlags) == 199,
               "DeclaredFlags moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        ChildForwardFailureCount) == 200,
               "ChildForwardFailureCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        ChildForwardFailureStatus) == 204,
               "ChildForwardFailureStatus moved");
/* And the v6 prefix in turn: v7 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        ChildForwardFailureStatus) +
                       sizeof(uint32_t) ==
                   APPLE_BCM_BT_TELEMETRY_V6_SIZE,
               "the frozen v6 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiCapsGateIoctl) ==
                   APPLE_BCM_BT_TELEMETRY_V6_SIZE,
               "v7 fields must be appended after the v6 prefix, never inserted");
/* Every v7 offset the offline decoder reads, anchored here. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiCapsGateField) == 212,
               "TransportDdiCapsGateField moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiCapsGateMask) == 213,
               "TransportDdiCapsGateMask moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        TransportDdiCapsGateChecked) == 214,
               "TransportDdiCapsGateChecked moved");
/* And the v7 prefix in turn: v8 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Reserved3) +
                       sizeof(uint8_t) ==
                   APPLE_BCM_BT_TELEMETRY_V7_SIZE,
               "the frozen v7 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedCount) ==
                   APPLE_BCM_BT_TELEMETRY_V7_SIZE,
               "v8 fields must be appended after the v7 prefix, never inserted");
/* Every v8 offset the offline decoder reads, anchored here. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        BarRefusedMappedLength) == 220,
               "BarRefusedMappedLength moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedOffset) == 224,
               "BarRefusedOffset moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedLength) == 228,
               "BarRefusedLength moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedStatus) == 232,
               "BarRefusedStatus moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedBar) == 236,
               "BarRefusedBar moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, BarRefusedReason) == 237,
               "BarRefusedReason moved");
/* And the v8 prefix in turn: v9 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Reserved4) +
                       sizeof(uint8_t) * 2 ==
                   APPLE_BCM_BT_TELEMETRY_V8_SIZE,
               "the frozen v8 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciCommandsWritten) ==
                   APPLE_BCM_BT_TELEMETRY_V8_SIZE,
               "v9 fields must be appended after the v8 prefix, never inserted");
/* Every v9 offset the offline decoder reads, anchored here. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciCommandsCompleted) ==
                   244,
               "HciCommandsCompleted moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciCommandTimeouts) ==
                   248,
               "HciCommandTimeouts moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciEventDropCount) == 252,
               "HciEventDropCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciAclDropCount) == 256,
               "HciAclDropCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciNoReaderCount) == 260,
               "HciNoReaderCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciLastCommandOpcode) ==
                   264,
               "HciLastCommandOpcode moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        HciLastCompletedOpcode) == 266,
               "HciLastCompletedOpcode moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciInboundQueueDepth) ==
                   268,
               "HciInboundQueueDepth moved");
/* And the v9 prefix in turn: v10 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, Reserved5) +
                       sizeof(uint8_t) * 2 ==
                   APPLE_BCM_BT_TELEMETRY_V9_SIZE,
               "the frozen v9 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPath) ==
                   APPLE_BCM_BT_TELEMETRY_V9_SIZE,
               "v10 fields must be appended after the v9 prefix, never inserted");
/* Every v10 offset the offline decoder reads, anchored here. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        StartPathPrecondition) == 273,
               "StartPathPrecondition moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathQuiesced) ==
                   274,
               "StartPathQuiesced moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathWindowMask) ==
                   276,
               "StartPathWindowMask moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathBootstage) ==
                   280,
               "StartPathBootstage moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathRtiStatus) ==
                   284,
               "StartPathRtiStatus moved");
/* And the v10 prefix in turn: v11 appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, StartPathRtiStatus) +
                       sizeof(uint32_t) ==
                   APPLE_BCM_BT_TELEMETRY_V10_SIZE,
               "the frozen v10 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, FailPhase) ==
                   APPLE_BCM_BT_TELEMETRY_V10_SIZE,
               "v11 fields must be appended after the v10 prefix, never "
               "inserted");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ResetAllowed) == 289,
               "ResetAllowed moved");
/* And the v11 prefix: v12's runtime block appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, InterruptCount) ==
                   APPLE_BCM_BT_TELEMETRY_V11_SIZE,
               "v12 fields must be appended after the v11 prefix, never "
               "inserted");
_Static_assert(APPLE_BCM_BT_TELEMETRY_V11_SIZE == 292,
               "the frozen v11 telemetry prefix moved");
_Static_assert(sizeof(APPLE_BCM_BT_TELEMETRY_EVENT_TRACE) == 16,
               "the event-trace entry is a wire format; it must stay 16 bytes");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, SpuriousInterruptCount)
                   == 296, "SpuriousInterruptCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DrainFromDpc) == 300,
               "DrainFromDpc moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DrainFromCommandPoll) ==
                   304, "DrainFromCommandPoll moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DrainFromReadIoctl) ==
                   308, "DrainFromReadIoctl moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DrainFromTimer) == 312,
               "DrainFromTimer moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, InboundEventsDelivered)
                   == 316, "InboundEventsDelivered moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, InboundAclDelivered) ==
                   320, "InboundAclDelivered moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciHostCommandsWritten)
                   == 324, "HciHostCommandsWritten moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciReplyMismatchCount)
                   == 328, "HciReplyMismatchCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        MaxEventDeliveryLatencyUs) == 332,
               "MaxEventDeliveryLatencyUs moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, MaxCommandLatencyUs) ==
                   336, "MaxCommandLatencyUs moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, RuntimePersistCount) ==
                   340, "RuntimePersistCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, AclFromMappedPoolCount)
                   == 344, "AclFromMappedPoolCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, MalformedCompletionCount)
                   == 348, "MalformedCompletionCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, TruncatedFrameCount) ==
                   352, "TruncatedFrameCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciLastMismatchOpcode)
                   == 356, "HciLastMismatchOpcode moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HciPendingOpcode) == 358,
               "HciPendingOpcode moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PollIntervalMs) == 360,
               "PollIntervalMs moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, EventQueueHighWater) ==
                   362, "EventQueueHighWater moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, AclQueueHighWater) ==
                   364, "AclQueueHighWater moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, MaxAclFrameLength) ==
                   366, "MaxAclFrameLength moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, MalformedCompletionRing)
                   == 368, "MalformedCompletionRing moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        MalformedCompletionLength) == 370,
               "MalformedCompletionLength moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PolledFallbackUsed) ==
                   372, "PolledFallbackUsed moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, EventTraceCount) == 373,
               "EventTraceCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, AclPayloadSource) == 374,
               "AclPayloadSource moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, EventTrace) == 376,
               "EventTrace moved");
/* And the v12 prefix: v13's poll-cost block appends, it does not rearrange. */
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PollTicks) ==
                   APPLE_BCM_BT_TELEMETRY_V12_SIZE,
               "v13 fields must be appended after the v12 prefix, never "
               "inserted");
_Static_assert(APPLE_BCM_BT_TELEMETRY_V12_SIZE == 504,
               "the frozen v12 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, DrainSkippedIdle) == 508,
               "DrainSkippedIdle moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PollIdleIntervalMs) ==
                   512, "PollIdleIntervalMs moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, PollTimerBackedOff) ==
                   514, "PollTimerBackedOff moved");
/* And the v13 prefix: v14's inbound-source block appends, it does not
 * rearrange. Every offline decode of a v13 record must keep working. */
_Static_assert(APPLE_BCM_BT_TELEMETRY_V13_SIZE == 516,
               "the frozen v13 telemetry prefix moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ScoInboundFrames) ==
                   APPLE_BCM_BT_TELEMETRY_V13_SIZE,
               "v14 fields must be appended after the v13 prefix, never "
               "inserted");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, ScoInboundDropped) ==
                   520, "ScoInboundDropped moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        EventPayloadMappedCount) == 524,
               "EventPayloadMappedCount moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        ExtendedInquiryResults) == 528,
               "ExtendedInquiryResults moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, LeMetaEvents) == 532,
               "LeMetaEvents moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        EventLastCompletionFlags) == 536,
               "EventLastCompletionFlags moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        EventLastCompletionRing) == 537,
               "EventLastCompletionRing moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        HostCommandLatencySamples) == 540,
               "HostCommandLatencySamples moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        HostCommandLatencyMaxUs) == 544,
               "HostCommandLatencyMaxUs moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        HostCommandLatencySumUs) == 548,
               "HostCommandLatencySumUs moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD,
                        HostCommandLatencyBuckets) == 556,
               "HostCommandLatencyBuckets moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HostCommandsUnmatched)
                   == 588, "HostCommandsUnmatched moved");
_Static_assert(offsetof(APPLE_BCM_BT_TELEMETRY_RECORD, HostCommandSlotExhausted)
                   == 592, "HostCommandSlotExhausted moved");
