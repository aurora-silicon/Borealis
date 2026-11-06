/* SPDX-License-Identifier: MIT */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS680_MINIPORT 1
#define NDIS_WDM 1
// WDK dependency order is significant.
#include <ndis.h>

#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>

#include <TlvGeneratorParser.hpp>

#include "../../../drivers/AppleCentauriWifi/CentauriWifiIoctl.h"
#include "../../../drivers/AppleCentauriWifi/CentauriWifiScan.h"
#include "replay.h"
extern "C" ULONGLONG ReplaySemihost(ULONGLONG, const void *);
static ULONG Failures;
extern "C" void *memset(void *P, int V, size_t N) {
    volatile UCHAR *p = (volatile UCHAR *)P;
    while (N--)
        *p++ = (UCHAR)V;
    return P;
}
extern "C" void *memcpy(void *D, const void *S, size_t N) {
    UCHAR *d = (UCHAR *)D;
    const UCHAR *s = (const UCHAR *)S;
    while (N--)
        *d++ = *s++;
    return D;
}
extern "C" int memcmp(const void *A, const void *B, size_t N) {
    const UCHAR *a = (const UCHAR *)A, *b = (const UCHAR *)B;
    while (N--) {
        if (*a != *b)
            return *a - *b;
        ++a;
        ++b;
    }
    return 0;
}
static UCHAR Pool[0x100000];
static SIZE_T PoolUsed;
static PVOID Allocations[2048];
static ULONG AllocCount, LiveAlloc, BadFree;
static LONG FailAfter = -1;
static PVOID NTAPI Alloc(POOL_FLAGS F, SIZE_T N, ULONG T) {
    (void)F;
    (void)T;
    N = (N + 15) & ~(SIZE_T)15;
    if (FailAfter == 0)
        return NULL;
    if (FailAfter > 0)
        --FailAfter;
    if (N > sizeof(Pool) - PoolUsed)
        return NULL;
    PVOID p = Pool + PoolUsed;
    PoolUsed += N;
    memset(p, 0, N);
    if (AllocCount >= 2048)
        return NULL;
    Allocations[AllocCount++] = p;
    ++LiveAlloc;
    return p;
}
static VOID NTAPI Free(PVOID P, ULONG T) {
    (void)T;
    for (ULONG i = 0; i < AllocCount; ++i)
        if (Allocations[i] == P) {
            Allocations[i] = NULL;
            --LiveAlloc;
            return;
        }
    ++BadFree;
}
extern "C" {
PVOID(NTAPI *__imp_ExAllocatePool2)(POOL_FLAGS, SIZE_T, ULONG) = Alloc;
VOID(NTAPI *__imp_ExFreePoolWithTag)(PVOID, ULONG) = Free;
ULONGLONG __security_cookie = 0xfeedface12345678ULL;
}
extern "C" VOID ReplayPrint(const char *Text) { ReplaySemihost(4, Text); }
extern "C" VOID ReplayCheck(BOOLEAN Yes, const char *Name) {
    ReplayPrint(Yes ? "PASS " : "FAIL ");
    ReplayPrint(Name);
    ReplayPrint("\n");
    if (!Yes)
        ++Failures;
}
extern "C" VOID ReplayHex(const char *Name, const UCHAR *Data, ULONG Size) {
    static const char digits[] = "0123456789abcdef";
    ReplayPrint("WIRE ");
    ReplayPrint(Name);
    ReplayPrint(" ");
    for (ULONG i = 0; i < Size; ++i) {
        char s[3] = {digits[Data[i] >> 4], digits[Data[i] & 15], 0};
        ReplayPrint(s);
    }
    ReplayPrint("\n");
}
extern "C" VOID ReplayExit(void) {
    ULONGLONG value[2] = {0x20026, Failures ? 1ULL : 0ULL};
    ReplayPrint(Failures ? "RESULT FAIL\n" : "RESULT PASS\n");
    ReplaySemihost(0x20, value);
}
extern "C" void ReplayUnexpectedRuntime(void) {
    ReplayCheck(FALSE, "unexpected runtime exception or cookie failure");
    ReplayExit();
}
static UCHAR *Request(ULONG *Size, ULONG Variant = 0) {
    WDI_SCAN_PARAMETERS p;
    TLV_CONTEXT c = {0, WDI_VERSION_LATEST};
    memset(p.BSSID.Address, 0xff, 6);
    p.ScanModeParameters.ScanRepeatCount = 1;
    p.ScanModeParameters.AllowedScanType = WDI_SCAN_TYPE_AUTO;
    p.ScanModeParameters.LiveUpdatesNeeded = 1;
    p.DwellTime.MaximumScanTime = 30000;
    WDI_SSID ssid;
    UCHAR name[] = {'N', '1'};
    p.SSIDList.ElementCount = 1;
    p.SSIDList.pElements = &ssid;
    p.SSIDList.MemoryInternallyAllocated = FALSE;
    if (Variant == 1) {
        ssid.ElementCount = 2;
        ssid.pElements = name;
        ssid.MemoryInternallyAllocated = FALSE;
        p.SSIDList.ElementCount = 1;
        p.SSIDList.pElements = &ssid;
        p.SSIDList.MemoryInternallyAllocated = FALSE;
    }
    if (Variant == 2)
        p.DwellTime.ActiveChannelDwellTime = 110;
    if (Variant == 3)
        p.ScanModeParameters.AllowedScanType = WDI_SCAN_TYPE_ACTIVE_ONLY;
    if (Variant == 4) {
        p.Optional.VendorIEs_IsPresent = TRUE;
        p.VendorIEs.pElements = name;
        p.VendorIEs.ElementCount = 2;
        p.VendorIEs.MemoryInternallyAllocated = FALSE;
    }
    UCHAR *data = NULL;
    NDIS_STATUS s = GenerateWdiTaskScanToIhv(&p, sizeof(WDI_MESSAGE_HEADER), &c, Size, &data);
    ReplayCheck(s == NDIS_STATUS_SUCCESS, "real WDK generated scan request");
    if (s != NDIS_STATUS_SUCCESS) {
        ReplayHex("wdk-error", (UCHAR *)&s, 4);
        ReplayExit();
    }
    if (s == NDIS_STATUS_SUCCESS) {
        WDI_MESSAGE_HEADER h = {3, 0, 0, 0x12345678, 0};
        memcpy(data, &h, sizeof(h));
    }
    return data;
}
static NTSTATUS Begin(struct _WIFI_DEVICE *W, ULONG Variant = 0) {
    ULONG size = 0;
    UCHAR *request = Request(&size, Variant);
    if (!request)
        return STATUS_UNSUCCESSFUL;
    ReplayHex("windows-scan-request", request, size);
    NTSTATUS s = WifiScanBeginWindows(W, request, size, WDI_VERSION_LATEST);
    FreeGenerated(request);
    return s;
}
static NTSTATUS Ack(struct _WIFI_DEVICE *W) {
    ReplayReply(0, 0);
    ReplayPoll();
    return WifiScanStep(W);
}
static NTSTATUS Event(struct _WIFI_DEVICE *W, ULONG Id, USHORT S = 0) {
    ReplayEvent(Id, S);
    ReplayPoll();
    return WifiScanStep(W);
}
static NTSTATUS CompleteChunk(struct _WIFI_DEVICE *W) {
    Ack(W);
    for (ULONG i = 0; i < 8; ++i)
        Event(W, 0x80000030);
    Ack(W);
    return Event(W, 0x80000005);
}
static ULONG Frame(UCHAR *p, UCHAR Id, BOOLEAN Probe) {
    memset(p, 0, 128);
    p[0] = Probe ? 0x50 : 0x80;
    p[16] = 2;
    p[21] = Id;
    p[24] = 0xef;
    p[25] = 0xbe;
    p[26] = 0xad;
    p[27] = 0xde;
    p[32] = 100;
    p[34] = 0x11;
    const UCHAR ies[] = {0, 4, 'T', 'e', 's', 't', 3, 1, 6, 48, 20, 1,   0, 0, 15, 172,
                         4, 1, 0,   0,   15,  172, 4, 1, 0, 0,  15, 172, 2, 0, 0};
    memcpy(p + 36, ies, sizeof(ies));
    return 36 + sizeof(ies);
}
static void CheckBss(const CEN_SCAN_BSS *Bss, BOOLEAN Probe) {
    UCHAR *wire = NULL;
    ULONG size = 0;
    TLV_CONTEXT context = {0, WDI_VERSION_LATEST};
    NTSTATUS s = WifiScanEncodeWindowsBss(Bss, 3, FALSE, WDI_VERSION_LATEST, &wire, &size);
    ReplayCheck(NT_SUCCESS(s), "encode BSS with actual WDK generator");
    if (!NT_SUCCESS(s))
        return;
    ReplayHex(Probe ? "probe-indication" : "beacon-indication", wire, size);
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS p;
    NDIS_STATUS ns = ParseWdiIndicationBssEntryListFromIhv(size - 16, wire + 16, &context, &p);
    WDI_MESSAGE_HEADER h;
    memcpy(&h, wire, 16);
    BOOLEAN good = ns == NDIS_STATUS_SUCCESS && h.PortId == 3 && h.TransactionId == 0 &&
                   p.DeviceDescriptor.ElementCount == 1;
    if (good) {
        auto &e = p.DeviceDescriptor.pElements[0];
        auto &f = Probe ? e.ProbeResponseFrame : e.BeaconFrame;
        good = f.ElementCount == Bss->FrameLength &&
               !memcmp(f.pElements, Bss->Frame, f.ElementCount) && e.SignalInfo.RSSI == -60 &&
               e.EntryAgeInfo.HostTimeStamp == 130000000001000000ULL &&
               e.ChannelInfo.ChannelNumber == 6 &&
               e.Optional.ProbeResponseFrame_IsPresent == Probe &&
               e.Optional.BeaconFrame_IsPresent == !Probe;
    }
    ReplayCheck(good, "WDK decoded BSS preserves raw frame, timestamp, RSSI and identities");
    CleanupParsedWdiIndicationBssEntryListFromIhv(&p);
    WifiScanFreeWindowsMessage(wire);
}
static void CheckCompletion(NDIS_STATUS Expected) {
    UCHAR *wire = NULL;
    ULONG size = 0;
    NTSTATUS s = WifiScanEncodeWindowsComplete(ReplayScan(), WDI_VERSION_LATEST, &wire, &size);
    ReplayCheck(NT_SUCCESS(s), "actual WDK completion generated");
    if (!NT_SUCCESS(s))
        return;
    WDI_MESSAGE_HEADER h;
    memcpy(&h, wire, 16);
    ReplayCheck(h.PortId == 3 && h.TransactionId == 0x12345678 && h.Status == Expected,
                "completion identity and true final status");
    ReplayHex("scan-completion", wire, size);
    WifiScanFreeWindowsMessage(wire);
}
extern "C" void CenScanReplayMain(void) {
    struct _WIFI_DEVICE *w = ReplayReset(TRUE);
    UCHAR frame[128];
    ULONG len = Frame(frame, 1, FALSE);
    ReplayCheck(ReplayLegacyScan() == STATUS_INVALID_DEVICE_STATE && !ReplayCommandCount() &&
                    ReplayConnected(),
                "blocking legacy IOCTL refuses connected scan without mutation");
    NTSTATUS first = Begin(w);
    ReplayCheck(first == STATUS_PENDING, "Windows request starts asynchronously while connected");
    if (first != STATUS_PENDING) {
        ReplayHex("begin-error", (UCHAR *)&first, 4);
        ReplayExit();
    }
    ReplayCheck(Begin(w) == STATUS_DEVICE_BUSY && ReplayCommandCount() == 1,
                "second task publishes no command");
    ReplayFrame(frame, len);
    ReplayPoll();
    ReplayEraseRx();
    ReplayCheck(ReplayCount() == 1 && !memcmp(ReplayScan()->Entries[0].Frame, frame, len),
                "frame owned after receive slot reuse");
    CheckBss(&ReplayScan()->Entries[0], FALSE);
    len = Frame(frame, 1, TRUE);
    ReplayFrame(frame, len);
    ReplayPoll();
    CheckBss(&ReplayScan()->Entries[0], TRUE);
    ReplayCheck(ReplayData(), "actual radio data drain continues during scan");
    for (ULONG chunk = 0; chunk < 3; ++chunk) {
        NTSTATUS s = CompleteChunk(w);
        ReplayCheck(s == (chunk == 2 ? STATUS_SUCCESS : STATUS_PENDING),
                    "three-chunk scan progresses only after stop and event");
    }
    ReplayCheck(ReplayConnected() && ReplayLinks() == 0 && ReplayDelays() == 0,
                "scan retains connection and never sleeps in step");
    ReplayCheck(ReplayCommandCount() == 6, "exactly three start and three stop commands");
    for (ULONG i = 0; i < 6; ++i) {
        const UCHAR *p = ReplayCommand(i);
        UCHAR expected[] = {1, 0, 0, 0x80, 0, 2, 0, 0x10, 110, 0, 110, 0, 0, 0};
        expected[0] = (UCHAR)(i / 2 + 1);
        ReplayCheck(p && p[20] == (i % 2 ? 1 : 15) && p[22] == 1 &&
                        (i % 2 || !memcmp(p + 24, expected, 14)),
                    "wire command follows pinned Linux recipe");
        ReplayHex("aci-command", p, i % 2 ? 24 : 38);
    }
    CheckCompletion(NDIS_STATUS_SUCCESS);
    for (ULONG variant = 1; variant <= 4; ++variant) {
        w = ReplayReset(FALSE);
        ReplayCheck(Begin(w, variant) == STATUS_NOT_SUPPORTED && !ReplayCommandCount(),
                    "unsupported Windows scan policy rejected before ACI");
    }
    w = ReplayReset(FALSE);
    ULONG size;
    UCHAR *r = Request(&size);
    ReplayCheck(WifiScanBeginWindows(w, r, size - 1, WDI_VERSION_LATEST) ==
                        STATUS_INVALID_PARAMETER &&
                    !ReplayCommandCount(),
                "truncated actual TLV rejected without command");
    FreeGenerated(r);
    w = ReplayReset(FALSE);
    r = Request(&size);
    FailAfter = 0;
    ReplayCheck(WifiScanBeginWindows(w, r, size, WDI_VERSION_LATEST) == STATUS_INVALID_PARAMETER &&
                    !ReplayCommandCount(),
                "WDK parser allocation failure has no ACI side effect");
    FailAfter = -1;
    FreeGenerated(r);
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayReply(0, 1);
    ReplayPoll();
    ReplayCheck(WifiScanStep(w) == STATUS_PENDING && ReplayScan()->Phase == CenScanStartAck,
                "stale sequence cannot acknowledge command");
    Ack(w);
    ReplayCheck(ReplayScan()->Phase == CenScanRunning, "correct sequence advances command");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayReplyThenStale();
    ReplayPoll();
    WifiScanStep(w);
    ReplayCheck(ReplayScan()->Phase == CenScanRunning,
                "expected ack survives following stale reply in same drain");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayTime(1600);
    ReplayCheck(WifiScanStep(w) == STATUS_IO_TIMEOUT && ReplayFaulted(),
                "missing start ack quarantines session");
    ULONG count = ReplayCommandCount();
    ReplayCheck(Begin(w) != STATUS_PENDING && ReplayCommandCount() == count,
                "faulted session cannot publish a fresh scan");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    ReplayCheck(Event(w, 0x80000005, 17) == STATUS_DEVICE_PROTOCOL_ERROR && ReplayFaulted(),
                "failed terminal event never advances or succeeds");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayReply(7, 0);
    ReplayPoll();
    ReplayCheck(WifiScanStep(w) == STATUS_DEVICE_PROTOCOL_ERROR && ReplayFaulted(),
                "failed start command quarantines without scan success");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    ReplayTime(8100);
    WifiScanStep(w);
    Ack(w);
    ReplayCheck(Event(w, 0x80000005) == STATUS_IO_TIMEOUT && !ReplayFaulted(),
                "deadline with proven stop returns clean timeout, never success");
    ReplayCheck(Begin(w) == STATUS_PENDING, "proven stopped timeout may admit next scan");
    w = ReplayReset(FALSE);
    ReplayLoseLease();
    ReplayCheck(Begin(w) == STATUS_DEVICE_NOT_READY && !ReplayCommandCount(),
                "missing lease cannot report a successful scan admission");
    w = ReplayReset(FALSE);
    Begin(w);
    ReplayLoseLease();
    ReplayCheck(WifiScanStep(w) == STATUS_DEVICE_NOT_READY,
                "lost lease with no prior error cannot complete successfully");
    w = ReplayReset(TRUE);
    Begin(w);
    WifiScanCancel(w);
    ReplayCheck(WifiScanStep(w) == STATUS_PENDING && ReplayCommandCount() == 1,
                "cancel waits for command acknowledgement");
    Ack(w);
    ReplayCheck(ReplayScan()->Phase == CenScanStopAck && ReplayCommandCount() == 2,
                "cancel publishes stop after acknowledgement");
    Event(w, 0x80000005);
    ReplayCheck(ReplayScan()->Phase == CenScanStopAck,
                "early terminal event still requires stop ack");
    ReplayCheck(Ack(w) == STATUS_CANCELLED && ReplayConnected() && !ReplayFaulted(),
                "acknowledged cancellation preserves connected session");
    CheckCompletion(NDIS_STATUS_REQUEST_ABORTED);
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    WifiScanCancel(w);
    WifiScanStep(w);
    Event(w, 0x80000005);
    ReplayTime(1600);
    ReplayCheck(WifiScanStep(w) == STATUS_IO_TIMEOUT && ReplayFaulted(),
                "terminal event without stop acknowledgement quarantines");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    WifiScanCancel(w);
    WifiScanStep(w);
    Ack(w);
    ReplayTime(1600);
    ReplayCheck(WifiScanStep(w) == STATUS_IO_TIMEOUT && ReplayFaulted(),
                "stop acknowledgement without terminal event quarantines");
    w = ReplayReset(TRUE);
    Begin(w);
    Ack(w);
    ReplayStopping();
    WifiScanStep(w);
    Ack(w);
    ReplayCheck(Event(w, 0x80000005) == STATUS_CANCELLED && ReplayConnected(),
                "D0 stopping uses bounded scan cancellation");
    w = ReplayReset(TRUE);
    Begin(w);
    Ack(w);
    Event(w, 0x80000003);
    ReplayCheck(!ReplayConnected() && ReplayLinks() == 1,
                "real disconnect during scan remains authoritative");
    w = ReplayReset(FALSE);
    Begin(w);
    Ack(w);
    len = Frame(frame, 1, FALSE);
    frame[len++] = 0;
    ReplayFrame(frame, len);
    ReplayPoll();
    ReplayCheck(!ReplayCount() && ReplayScan()->InvalidFrames == 1,
                "truncated IE rejected without fabricated BSS");
    for (ULONG i = 0; i < 65; ++i) {
        len = Frame(frame, (UCHAR)i, FALSE);
        ReplayFrame(frame, len);
        ReplayPoll();
    }
    ReplayCheck(ReplayCount() == 64 && ReplayScan()->DroppedEntries == 1,
                "BSS cache bounded with explicit overflow");
    CompleteChunk(w);
    CompleteChunk(w);
    ReplayCheck(CompleteChunk(w) == STATUS_BUFFER_OVERFLOW,
                "cache exhaustion cannot yield complete success");
    w = ReplayReset(FALSE);
    ReplayCheck(ReplayLegacyRun(FALSE) == STATUS_SUCCESS && ReplayCommandCount() == 6,
                "legacy blocking scan executes same three-chunk engine");
    w = ReplayReset(FALSE);
    ReplayCheck(ReplayLegacyRun(TRUE) == STATUS_CANCELLED && ReplayCommandCount() == 2 &&
                    !ReplayFaulted(),
                "actual WDF request cancellation waits for stop acknowledgement and event");
    w = ReplayReset(TRUE);
    Begin(w);
    ReplayCheck(ReplayDisconnect() == STATUS_DEVICE_BUSY && ReplayCommandCount() == 1 &&
                    ReplayLinks() == 0 && ReplayConnected(),
                "disconnect cannot overwrite active scan or mutate link state");
    ReplayCheck(!LiveAlloc && !BadFree,
                "WDK request and indication allocations released exactly once");
    ReplayExit();
}
