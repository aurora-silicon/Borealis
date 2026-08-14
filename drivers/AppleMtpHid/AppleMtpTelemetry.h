/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Shared telemetry page for AppleMtpHid.
 *
 * MTP_LOG is KdPrintEx, which nothing on the J813 bring-up rig can see, so
 * every question about the bootstrap state machine used to cost a boot with
 * a hypervisor MMIO tracer armed.  Instead the driver publishes its state
 * into the LAST 4 KiB of the firmware staging window, which the hypervisor
 * (m1n1) can read at any time without the guest's cooperation:
 *
 *   driver VA : FirmwareStaging.Base + FirmwareStaging.Length - 4 KiB
 *   guest IPA : 0x18FF000  (staging window base 0x1800000 + 0xFF000)
 *   physical  : 0x100200FF000 (carveout base 0x10020000000 + 0xFF000)
 *
 * The staging copy never reaches this tail: the firmware payload is bounded
 * by FirmwareStagingCapacity (window length minus this page), and the parse
 * caps payloads at APPLE_MTP_FIRMWARE_MAX_DATA_SIZE anyway.  Decode with
 * tools/decode-apple-mtp-hid-telemetry.py, which must dc-civac the physical
 * range first: the guest writes through a NonCacheable mapping while m1n1
 * reads through a cacheable one.
 *
 * This header is layout only and deliberately portable (C99 + stdint): the
 * host-side unit tests compile it to pin the exact offsets the Python
 * decoder hardcodes.  The kernel-side writers live in AppleMtpHidDriver.c.
 *
 * Write discipline (the page is device-mapped, so no interlocked RMW on it):
 * the sequence counter lives in the cached device context; a writer claims a
 * slot with InterlockedIncrement there, invalidates the entry's Seq, fills
 * the fields with plain volatile stores, barriers, then stores Seq last and
 * mirrors it to WriteSeq.  A reader treats an entry as live iff
 * Seq != 0 && WriteSeq - Seq < RingEntries.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define APPLE_MTP_TELEMETRY_MAGIC        UINT32_C(0x5450544D) /* 'MTPT' LE */
/*
 * Version 2 widened the endpoint snapshot to 16 bytes for per-endpoint
 * delivery counts and added PrecisionInputMode.  Version 3 added the VHF
 * upstream-liveness counters; a v2 page reports them as zero, which is
 * exactly the value that means "nothing is listening", so the decoder
 * refuses anything older rather than inviting that misreading.
 */
#define APPLE_MTP_TELEMETRY_VERSION      5U
#define APPLE_MTP_TELEMETRY_PAGE_SIZE    4096U
#define APPLE_MTP_TELEMETRY_RING_OFFSET  2048U
#define APPLE_MTP_TELEMETRY_RING_ENTRIES 128U
#define APPLE_MTP_TELEMETRY_ENDPOINTS    4U

/*
 * Version 5 adds the raw wire-frame ring.
 *
 * Every counter above it is a summary, and a summary can say "the reports were
 * empty" but never why.  Both remaining explanations for dead input produce
 * MouseReportsWithMotion == 0: the device really is sending empty frames, or
 * it is sending good frames this driver mis-parses.  Only the bytes separate
 * them, so capture the bytes.
 *
 * 108 payload bytes covers every frame this device is known to emit: the
 * bare-metal captures are 38 (no fingers), 68 (one) and 98 (two), and the
 * keyboard's are 10.  Longer frames are truncated and flagged by Length >
 * Captured rather than dropped.
 */
#define APPLE_MTP_TELEMETRY_RAW_FRAMES    8U
#define APPLE_MTP_TELEMETRY_RAW_FRAME_MAX 108U

/* APPLE_MTP_TELEMETRY_EVENT.Kind */
typedef enum _APPLE_MTP_TELEMETRY_KIND {
    AppleMtpTelemetryKindNone = 0,
    AppleMtpTelemetryKindCmdSent,      /* bootstrap command transmitted */
    AppleMtpTelemetryKindCmdComplete,  /* ACK consumed, step advanced */
    AppleMtpTelemetryKindRewind,       /* WaitX -> NeedX retry granted */
    AppleMtpTelemetryKindFail,         /* endpoint failed terminally */
    AppleMtpTelemetryKindInitFail,     /* INIT/descriptor parse rejected */
    AppleMtpTelemetryKindReady,        /* device READY event for interface */
    AppleMtpTelemetryKindStmReady,     /* STM barrier latched */
    AppleMtpTelemetryKindVhfCreate,    /* VhfCreate/VhfStart outcome */
    AppleMtpTelemetryKindPrepareHw,    /* EvtPrepareHardware outcome */
    AppleMtpTelemetryKindD0Entry,
    AppleMtpTelemetryKindD0Exit,
    AppleMtpTelemetryKindSendFail,     /* bootstrap TX failed */
    AppleMtpTelemetryKindResourceFail  /* NeedResources pass failed */
} APPLE_MTP_TELEMETRY_KIND;

/* APPLE_MTP_TELEMETRY_EVENT.SiteId -- one per call site, never reused. */
typedef enum _APPLE_MTP_TELEMETRY_SITE {
    AppleMtpTelemetrySiteNone = 0,
    AppleMtpTelemetrySiteSendCmd,          /* work item, TX succeeded */
    AppleMtpTelemetrySiteAckComplete,      /* ACK path, step advanced */
    AppleMtpTelemetrySiteAckMalformed,     /* ACK failed AppleMtpValidateAck */
    AppleMtpTelemetrySiteAckDeviceNak,     /* device ReturnCode != 0 */
    AppleMtpTelemetrySiteAckStateMismatch, /* ACK for a state we are not in */
    AppleMtpTelemetrySiteTimeoutSweep,     /* 100 ms sweep expired a command */
    AppleMtpTelemetrySiteInitIterator,     /* INIT block stream rejected */
    AppleMtpTelemetrySiteInitDescriptor,   /* HID descriptor block rejected */
    AppleMtpTelemetrySiteInitGpioRecord,   /* GPIO_REQUEST block rejected */
    AppleMtpTelemetrySiteInitReportIds,    /* descriptor report-id scan failed */
    AppleMtpTelemetrySiteInitPrecision,    /* precision descriptor build failed */
    AppleMtpTelemetrySiteControlReady,     /* READY event accepted */
    AppleMtpTelemetrySiteStmLatch,         /* control endpoint latched StmReady */
    AppleMtpTelemetrySiteVhfCreate,        /* VhfCreate/VhfStart result */
    AppleMtpTelemetrySiteSendNotReady,     /* TX refused: Active == 0 */
    AppleMtpTelemetrySiteSendFail,         /* TX failed hard */
    AppleMtpTelemetrySiteResources,        /* PrepareEndpointResources failed */
    AppleMtpTelemetrySiteD0Entry,
    AppleMtpTelemetrySiteD0Exit,
    AppleMtpTelemetrySiteD0ExitRewind,     /* in-flight command abandoned */
    AppleMtpTelemetrySiteGpioService,      /* GPIO pulse path failed (dead on J813) */
    AppleMtpTelemetrySitePrecisionRebuild, /* post-dimensions rebuild failed */
    AppleMtpTelemetrySiteVhfChildSeed      /* bound a VHF child by hand */
} APPLE_MTP_TELEMETRY_SITE;

/* APPLE_MTP_TELEMETRY_ENDPOINT.Flags */
#define APPLE_MTP_TELEMETRY_FLAG_PRESENT             0x01U
#define APPLE_MTP_TELEMETRY_FLAG_DESCRIPTOR_COMPLETE 0x02U
#define APPLE_MTP_TELEMETRY_FLAG_READY               0x04U
#define APPLE_MTP_TELEMETRY_FLAG_FIRMWARE_PREPARED   0x08U
#define APPLE_MTP_TELEMETRY_FLAG_CREATE_PENDING      0x10U
#define APPLE_MTP_TELEMETRY_FLAG_VHF_CREATE_STARTED  0x20U
#define APPLE_MTP_TELEMETRY_FLAG_VHF_LIVE            0x40U

typedef struct _APPLE_MTP_TELEMETRY_EVENT {
    uint32_t Seq;        /* claim value, written last; 0 = never/mid-write */
    uint8_t  Interface;  /* 0xFF = device-scope */
    uint8_t  Kind;       /* APPLE_MTP_TELEMETRY_KIND */
    uint8_t  SiteId;     /* APPLE_MTP_TELEMETRY_SITE */
    uint8_t  StateAfter; /* APPLE_MTP_BOOTSTRAP_STATE after the event */
    uint32_t Status;     /* NTSTATUS, or (mtpStatus << 16) | ReturnCode */
    uint32_t Aux;        /* Attempts, command id, or counter */
} APPLE_MTP_TELEMETRY_EVENT;

typedef struct _APPLE_MTP_TELEMETRY_ENDPOINT {
    uint8_t  State;      /* APPLE_MTP_BOOTSTRAP_STATE */
    uint8_t  Attempts;
    uint8_t  Kind;       /* APPLE_MTP_HID_ENDPOINT_KIND */
    uint8_t  Interface;
    uint8_t  Flags;      /* APPLE_MTP_TELEMETRY_FLAG_* */
    uint8_t  Reserved;
    uint16_t DescriptorLength;
    /*
     * Per-endpoint delivery counts.  The page-level ReportsSubmitted is a
     * single total, which cannot answer the only question that matters when
     * one device works and another does not: did *this* endpoint ever deliver
     * anything?  Measured on J813 with 864 reports submitted and a dead
     * keyboard, the total could not distinguish "the keyboard sent nothing"
     * from "the keyboard sent reports Windows ignored".
     */
    uint32_t ReportsSubmitted;
    uint32_t ReportsDropped;
} APPLE_MTP_TELEMETRY_ENDPOINT;

/*
 * One captured input frame, exactly as it arrived on the wire.
 *
 * This is the payload handed to AppleTrackpadPrecisionTranslateMtp (the MTP
 * message payload, report id included), so a capture can be replayed offline
 * through the shipping translate path byte for byte.
 */
typedef struct _APPLE_MTP_TELEMETRY_RAW_FRAME {
    uint32_t Seq;       /* claim value, written last; 0 = never written */
    uint16_t Length;    /* bytes on the wire, before truncation */
    uint8_t  Interface; /* MTP interface the frame arrived on */
    uint8_t  Captured;  /* bytes valid in Data */
    uint8_t  Data[APPLE_MTP_TELEMETRY_RAW_FRAME_MAX];
} APPLE_MTP_TELEMETRY_RAW_FRAME;

typedef struct _APPLE_MTP_TELEMETRY_PAGE {
    uint32_t Magic;
    uint16_t Version;
    uint16_t PageSize;
    uint32_t RingOffset;
    uint32_t RingEntries;
    uint32_t WriteSeq;   /* plain-store mirror of the context claim counter */
    uint32_t Reserved0[3];
    /* Globals, refreshed by AppleMtpTelemetrySync(). */
    uint32_t InterruptCount;
    uint32_t PacketCount;
    uint32_t FramingErrors;
    uint32_t ReportsSubmitted;
    uint32_t ReportsDropped;
    uint32_t Active;
    uint32_t StmReady;
    uint32_t LastNtStatus;
    uint32_t PrepareHardwareStatus;
    uint32_t D0EntryCount;
    uint32_t D0ExitCount;
    uint32_t TimeoutSweepHits;
    uint32_t WorkItemPasses;
    /*
     * The trackpad's Precision Touchpad Input Mode, as last set by the host.
     * Zero means the host never selected multitouch, so the pad is still
     * speaking the mouse collection -- which is the expected steady state in
     * an environment that does not load the PTP stack.
     */
    uint32_t PrecisionInputMode;
    /*
     * Proof that something upstream is actually listening.
     *
     * VhfReadReportSubmit returns success whether or not a driver is bound
     * above the virtual HID device, so a submitted count cannot distinguish
     * "delivered" from "delivered into the void" -- measured on J813, 650
     * trackpad and 20 keyboard reports submitted with no cursor and no keys.
     *
     * VhfUpstreamCalls counts VHF async feature/output operations, which only
     * arrive when an upper driver issues one, so a nonzero value does prove a
     * binding.
     *
     * VhfReadyCallbacks CANNOT.  It is structurally pinned at zero:
     * EvtVhfReadyForNextReadReport is deliberately not registered, because
     * registering it opts into VHF's flow-controlled mode, which on J813
     * accepted exactly one report per endpoint and rejected the next 739.  Do
     * not read this counter as evidence of anything -- an earlier revision of
     * this comment claimed both staying at zero means nothing is bound, and
     * that reading cost a wrong diagnosis.
     */
    uint32_t VhfReadyCallbacks;
    uint32_t VhfUpstreamCalls;
    APPLE_MTP_TELEMETRY_ENDPOINT Endpoint[APPLE_MTP_TELEMETRY_ENDPOINTS];
    /*
     * Does a submitted report actually carry movement?
     *
     * ReportsSubmitted counts what was handed to VHF, not what was in it.  The
     * two remaining explanations for a frozen cursor -- the device frames are
     * not what we think, versus Windows discarding good reports -- differ
     * exactly here.  MouseReportsWithMotion at ~0 against a large submitted
     * count means the reports are empty; near-parity means they are good and
     * are being dropped above us.
     */
    uint32_t MouseReportsWithMotion;
    int32_t  LastMouseDx;
    int32_t  LastMouseDy;
    uint32_t LastContactCount;
    /*
     * Raw wire frames.  RawFrameCount is every input frame seen (so it can be
     * compared against ReportsSubmitted); the ring holds the most recent
     * APPLE_MTP_TELEMETRY_RAW_FRAMES of them.
     */
    uint32_t RawFrameCount;
    uint32_t RawFrameDropped;
    APPLE_MTP_TELEMETRY_RAW_FRAME RawFrame[APPLE_MTP_TELEMETRY_RAW_FRAMES];
    uint8_t  Reserved2[APPLE_MTP_TELEMETRY_RING_OFFSET - 1112U];
    APPLE_MTP_TELEMETRY_EVENT Ring[APPLE_MTP_TELEMETRY_RING_ENTRIES];
} APPLE_MTP_TELEMETRY_PAGE;

/*
 * The Python decoder hardcodes these numbers; a layout drift must fail the
 * host tests, not the debugging session.
 */
_Static_assert(sizeof(APPLE_MTP_TELEMETRY_EVENT) == 16,
               "telemetry event must be 16 bytes");
_Static_assert(sizeof(APPLE_MTP_TELEMETRY_ENDPOINT) == 16,
               "telemetry endpoint snapshot must be 16 bytes");
_Static_assert(offsetof(APPLE_MTP_TELEMETRY_PAGE, InterruptCount) == 32,
               "globals must start at offset 32");
_Static_assert(offsetof(APPLE_MTP_TELEMETRY_PAGE, Endpoint) == 96,
               "endpoint snapshots must start at offset 96");
_Static_assert(offsetof(APPLE_MTP_TELEMETRY_PAGE, MouseReportsWithMotion) == 160,
               "motion counters must start at offset 160");
_Static_assert(sizeof(APPLE_MTP_TELEMETRY_RAW_FRAME) == 116,
               "raw frame capture must be 116 bytes");
_Static_assert(offsetof(APPLE_MTP_TELEMETRY_PAGE, RawFrameCount) == 176,
               "raw frame counters must start at offset 176");
_Static_assert(offsetof(APPLE_MTP_TELEMETRY_PAGE, RawFrame) == 184,
               "raw frame ring must start at offset 184");
_Static_assert(offsetof(APPLE_MTP_TELEMETRY_PAGE, Ring) ==
                   APPLE_MTP_TELEMETRY_RING_OFFSET,
               "ring must start at APPLE_MTP_TELEMETRY_RING_OFFSET");
_Static_assert(sizeof(APPLE_MTP_TELEMETRY_PAGE) ==
                   APPLE_MTP_TELEMETRY_PAGE_SIZE,
               "telemetry page must be exactly one 4 KiB page");
