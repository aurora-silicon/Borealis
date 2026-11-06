/* SPDX-License-Identifier: MIT */
/* Actual radio code. Only OS time, transport MMIO and queues are modeled. */
#include "../../../drivers/AppleCentauriWifi/CentauriWifi.h"
#include "replay.h"
static ULONGLONG Clock;
static VOID ReplaySystemTime(PLARGE_INTEGER Time) {
    Time->QuadPart = 130000000000000000ULL + Clock * 10000;
}
#undef KeQuerySystemTime
#define KeQuerySystemTime ReplaySystemTime
#include "../../../drivers/AppleCentauriWifi/CentauriWifiRadio.c"
static WDFFUNC WdfTable[512];
const WDFFUNC *WdfFunctions_01033 = WdfTable;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
static WIFI_DEVICE Device;
static UCHAR Window[0x1000000];
static USHORT Indices[4][1024];
static UCHAR Commands[128][64];
static ULONG CommandCount, Links, Delays;
static USHORT LastCommandHead;
static BOOLEAN AutoFirmware, AutoCancel;
static ULONG AutoAcked;

USHORT CenGet16(const VOID *P) {
    const UCHAR *p = P;
    return p[0] | (p[1] << 8);
}
ULONG CenGet32(const VOID *P) {
    const UCHAR *p = P;
    return CenGet16(p) | ((ULONG)CenGet16(p + 2) << 16);
}
VOID CenPut16(VOID *P, USHORT V) {
    UCHAR *p = P;
    p[0] = (UCHAR)V;
    p[1] = (UCHAR)(V >> 8);
}
VOID CenPut32(VOID *P, ULONG V) {
    CenPut16(P, (USHORT)V);
    CenPut16((UCHAR *)P + 2, (USHORT)(V >> 16));
}
VOID CenPut64(VOID *P, UINT64 V) {
    CenPut32(P, (ULONG)V);
    CenPut32((UCHAR *)P + 4, (ULONG)(V >> 32));
}
UINT64 CenNow(VOID) { return Clock; }
VOID CenDelay(ULONG Ms) {
    ++Delays;
    Clock += Ms;
    if (AutoFirmware) {
        if ((Device.ScanState.Phase == CenScanStartAck ||
             Device.ScanState.Phase == CenScanStopAck) &&
            AutoAcked != CommandCount) {
            ReplayReply(0, 0);
            AutoAcked = CommandCount;
        } else if (Device.ScanState.Phase == CenScanRunning) {
            ReplayEvent(0x80000030, 0);
        } else if (Device.ScanState.Phase == CenScanStopping) {
            ReplayEvent(0x80000005, 0);
        }
    }
}
BOOLEAN CenHealthy(CEN_DEVICE *C) { return C->Lease && C->Running && !C->Faulted; }
NTSTATUS CenFault(CEN_DEVICE *C, NTSTATUS S) {
    C->Faulted = TRUE;
    C->Running = FALSE;
    C->LastError = S;
    return S;
}
USHORT CenIndex(CEN_DEVICE *C, ULONG A, USHORT R) {
    UNREFERENCED_PARAMETER(C);
    return Indices[A][R];
}
VOID CenPublish(CEN_DEVICE *C, ULONG A, USHORT R, USHORT V) {
    UNREFERENCED_PARAMETER(C);
    Indices[A][R] = V;
}
VOID CenDoorbell(CEN_DEVICE *C, ULONG R, ULONG V) {
    UNREFERENCED_PARAMETER(C);
    UNREFERENCED_PARAMETER(R);
    UNREFERENCED_PARAMETER(V);
    if (Indices[3][1] != LastCommandHead) {
        ReplayCheck(CommandCount < 128, "bounded command transcript");
        if (CommandCount < 128)
            RtlCopyMemory(Commands[CommandCount++], Window + 0x600000 + LastCommandHead * 2048, 64);
        LastCommandHead = Indices[3][1];
    }
}
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *M, USHORT L) {
    UNREFERENCED_PARAMETER(C);
    UNREFERENCED_PARAMETER(M);
    UNREFERENCED_PARAMETER(L);
    ReplayCheck(FALSE, "scan must not issue bootstrap messages");
    return STATUS_NOT_SUPPORTED;
}
VOID WifiLink(WIFI_DEVICE *W, BOOLEAN Connected) {
    ++Links;
    W->Connected = Connected;
}
VOID CenFifoClear(CEN_FIFO *Q) { Q->Read = Q->Write = 0; }
BOOLEAN CenFifoPush(CEN_FIFO *Q, const VOID *P, ULONG L) {
    ULONG next = (Q->Write + 1) % CEN_FIFO_COUNT;
    if (next == Q->Read || L > CEN_MAX_PACKET)
        return FALSE;
    Q->Packets[Q->Write].Length = L;
    RtlCopyMemory(Q->Packets[Q->Write].Bytes, P, L);
    Q->Write = next;
    return TRUE;
}
BOOLEAN CenFifoPeek(CEN_FIFO *Q, CEN_PACKET *P) {
    if (Q->Read == Q->Write)
        return FALSE;
    *P = Q->Packets[Q->Read];
    return TRUE;
}
VOID CenFifoPop(CEN_FIFO *Q) {
    if (Q->Read != Q->Write)
        Q->Read = (Q->Read + 1) % CEN_FIFO_COUNT;
}
static SIZE_T NTAPI Compare(const VOID *A, const VOID *B, SIZE_T N) {
    SIZE_T i;
    for (i = 0; i < N && ((const UCHAR *)A)[i] == ((const UCHAR *)B)[i]; ++i) {
    }
    return i;
}
SIZE_T(NTAPI *__imp_RtlCompareMemory)(const VOID *, const VOID *, SIZE_T) = Compare;
WIFI_DEVICE *ReplayReset(BOOLEAN Connected) {
    RtlZeroMemory(&Device, sizeof(Device));
    RtlZeroMemory(Window, sizeof(Window));
    RtlZeroMemory(Indices, sizeof(Indices));
    RtlZeroMemory(Commands, sizeof(Commands));
    Clock = 100;
    Links = Delays = CommandCount = LastCommandHead = 0;
    Device.Ready = Device.Bus.Running = TRUE;
    Device.Connected = Device.UsedSession = Connected;
    Device.Bus.Lease = &Device;
    Device.Bus.Window.Va = Window;
    Device.Bus.Window.DeviceAddress = 0x10000000;
    Device.Bus.Window.Length = sizeof(Window);
    Device.RxPost[2] = 191;
    Device.RxPost[3] = 95;
    Device.RxPost[4] = 191;
    return &Device;
}
CEN_SCAN_STATE *ReplayScan(VOID) { return &Device.ScanState; }
ULONG ReplayCount(VOID) { return Device.Scan.Count; }
ULONG ReplayLinks(VOID) { return Links; }
ULONG ReplayDelays(VOID) { return Delays; }
BOOLEAN ReplayConnected(VOID) { return Device.Connected; }
BOOLEAN ReplayFaulted(VOID) { return Device.Bus.Faulted; }
VOID ReplayStopping(VOID) { Device.Stopping = 1; }
VOID ReplayLoseLease(VOID) {
    Device.Bus.Lease = NULL;
    Device.Bus.LastError = STATUS_SUCCESS;
}
VOID ReplayTime(ULONGLONG Now) { Clock = Now; }
ULONG ReplayCommandCount(VOID) { return CommandCount; }
const UCHAR *ReplayCommand(ULONG I) { return I < CommandCount ? Commands[I] : NULL; }
static VOID Packet(USHORT Ring, ULONG Id, USHORT Sequence, USHORT Status, const UCHAR *Payload,
                   USHORT Size) {
    USHORT slot = Device.RxNext[Ring];
    UCHAR *p = Window + ControlBuffers[Ring] + slot * 2048;
    RtlZeroMemory(p, 2048);
    CenPut16(p + 14, Status);
    CenPut16(p + 16, Size + 24);
    CenPut16(p + 18, Sequence);
    CenPut32(p + 20, Id);
    if (Size)
        RtlCopyMemory(p + 24, Payload, Size);
    Window[ControlTr(Ring) + slot * 16 + 15] |= 4;
}
VOID ReplayReply(USHORT Status, LONG Delta) {
    const UCHAR *p = Commands[CommandCount - 1];
    Packet(2, CenGet32(p + 20), (USHORT)(CenGet16(p + 18) + Delta), Status, NULL, 0);
    Indices[1][1] = Indices[3][1];
}
VOID ReplayReplyThenStale(VOID) {
    USHORT slot = Device.RxNext[2];
    ReplayReply(0, 0);
    Device.RxNext[2] = (USHORT)((slot + 1) % 192);
    ReplayReply(0, 1);
    Device.RxNext[2] = slot;
}
NTSTATUS ReplayLegacyScan(VOID) { return WifiScan(&Device, NULL); }
NTSTATUS ReplayDisconnect(VOID) { return WifiDisconnect(&Device); }
static BOOLEAN NTAPI IsCanceled(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request) {
    UNREFERENCED_PARAMETER(Globals);
    ReplayCheck(Request == (WDFREQUEST)1, "actual WDF cancellation dispatch preserves request");
    return AutoCancel && Clock >= 102;
}
NTSTATUS ReplayLegacyRun(BOOLEAN Cancel) {
    WdfTable[WdfRequestIsCanceledTableIndex] = (WDFFUNC)IsCanceled;
    AutoFirmware = TRUE;
    AutoCancel = Cancel;
    AutoAcked = 0;
    NTSTATUS status = WifiScan(&Device, (WDFREQUEST)1);
    AutoFirmware = FALSE;
    return status;
}
VOID ReplayEvent(ULONG Id, USHORT Status) {
    Packet(3, Id, 0, Status, NULL, 0);
    ReplayHex("aci-event", Window + ControlBuffers[3] + Device.RxNext[3] * 2048, 24);
}
VOID ReplayFrame(const UCHAR *Frame, ULONG Size) {
    UCHAR payload[2024];
    RtlZeroMemory(payload, sizeof(payload));
    payload[0x16] = (UCHAR)-60;
    payload[0x17] = (UCHAR)-72;
    if (Size > 1928)
        Size = 1928;
    RtlCopyMemory(payload + 96, Frame, Size);
    Packet(4, 0, 0, 0, payload, (USHORT)(Size + 96));
}
VOID ReplayEraseRx(VOID) { RtlZeroMemory(Window + 0x700000, 192 * 2048); }
NTSTATUS ReplayPoll(VOID) { return WifiPoll(&Device); }
BOOLEAN ReplayData(VOID) {
    UCHAR *d = Window + 0x240000;
    CEN_PACKET p;
    Device.DataReady = TRUE;
    Indices[3][12] = 127;
    Indices[1][12] = 127;
    Indices[0][207] = 1;
    CenPut32(d, 12u << 16);
    CenPut16(d + 4, 1);
    CenPut16(d + 6, 64);
    for (ULONG i = 0; i < 64; ++i)
        Window[0xe00000 + i] = (UCHAR)i;
    return NT_SUCCESS(WifiPoll(&Device)) && CenFifoPeek(&Device.Rx, &p) && p.Length == 64 &&
           p.Bytes[63] == 63;
}
