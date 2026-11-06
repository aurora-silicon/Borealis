/* SPDX-License-Identifier: MIT */
/* Native message boundary only. This file does not register a WifiCx device. */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS680_MINIPORT 1
#define NDIS_WDM 1
// WDK dependency order is significant.
#include <ndis.h>

#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>

#include <TlvGeneratorParser.hpp>

#include "CentauriWifiIoctl.h"
#include "CentauriWifiScan.h"

/* Required by the WDK parser, including its internally owned arrays. The
 * caller-supplied AllocationContext is not an address or allocator function. */
void *__cdecl operator new(size_t Size, ULONG_PTR Context) noexcept {
    UNREFERENCED_PARAMETER(Context);
    if (!Size || Size > 0x10000)
        return nullptr;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, 'sneC');
}
void __cdecl operator delete(void *Pointer) noexcept {
    if (Pointer)
        ExFreePoolWithTag(Pointer, 'sneC');
}
void __cdecl operator delete[](void *Pointer) noexcept { operator delete(Pointer); }
void __cdecl operator delete[](void *Pointer, size_t) noexcept { operator delete(Pointer); }

extern "C" NTSTATUS WifiScanBeginWindows(struct _WIFI_DEVICE *W, const UCHAR *Message, ULONG Length,
                                         ULONG PeerVersion) {
    WDI_MESSAGE_HEADER header;
    WDI_SCAN_PARAMETERS parsed;
    TLV_CONTEXT context = {0, PeerVersion};
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    if (!W || !Message || Length < sizeof(header) || Length > 8192 ||
        PeerVersion < WDI_VERSION_MIN_SUPPORTED || PeerVersion > WDI_VERSION_LATEST)
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(&header, Message, sizeof(header));
    if (header.Reserved || !header.TransactionId || header.PortId == WDI_PORT_ID_ADAPTER)
        return STATUS_INVALID_PARAMETER;
    NDIS_STATUS result =
        ParseWdiTaskScanToIhv(Length - sizeof(header), Message + sizeof(header), &context, &parsed);
    /* WDK ArrayOfElements destructors release partially parsed allocations
     * on this return as well as the explicit Cleanup success path below. */
    if (result != NDIS_STATUS_SUCCESS)
        return STATUS_INVALID_PARAMETER;
    bool wildcard = true;
    for (unsigned i = 0; i < sizeof(parsed.BSSID.Address); ++i)
        if (parsed.BSSID.Address[i] != 0xff)
            wildcard = false;
    for (unsigned i = 0; i < parsed.SSIDList.ElementCount; ++i)
        if (parsed.SSIDList.pElements[i].ElementCount)
            wildcard = false;
    if (wildcard && parsed.SSIDList.ElementCount <= 1 && !parsed.Optional.VendorIEs_IsPresent &&
        !parsed.Optional.BandChannelList_IsPresent &&
        !parsed.Optional.SixGHzBandChannelList_IsPresent &&
        parsed.ScanModeParameters.ScanRepeatCount == 1 &&
        parsed.ScanModeParameters.AllowedScanType == WDI_SCAN_TYPE_AUTO &&
        parsed.ScanModeParameters.LiveUpdatesNeeded <= 1 &&
        !parsed.DwellTime.ActiveChannelDwellTime && !parsed.DwellTime.PassiveChannelDwellTime &&
        parsed.DwellTime.MaximumScanTime &&
        parsed.DwellTime.MaximumScanTime <= CEN_SCAN_BUDGET_MS) {
        status = WifiScanBegin(W, parsed.DwellTime.MaximumScanTime);
        if (status == STATUS_PENDING) {
            WifiScanBindWindows(W, header.PortId, header.TransactionId);
        }
    }
    CleanupParsedWdiTaskScanToIhv(&parsed);
    return status;
}

extern "C" NTSTATUS WifiScanEncodeWindowsBss(const CEN_SCAN_BSS *Bss, USHORT PortId, BOOLEAN Cached,
                                             ULONG PeerVersion, UCHAR **Message, ULONG *Length) {
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!Bss || Bss->FrameLength < 36 || Bss->FrameLength > CEN_SCAN_FRAME_MAX ||
        Bss->Bss.Band > 1 || PortId == WDI_PORT_ID_ADAPTER || Cached > 1 ||
        PeerVersion < WDI_VERSION_MIN_SUPPORTED || PeerVersion > WDI_VERSION_LATEST)
        return STATUS_INVALID_PARAMETER;
    WDI_BSS_ENTRY_CONTAINER entry;
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS entries;
    TLV_CONTEXT context = {0, PeerVersion};
    RtlCopyMemory(entry.BSSID.Address, Bss->Bss.Bssid, 6);
    WDI_BYTE_BLOB *frame = Bss->ProbeResponse ? &entry.ProbeResponseFrame : &entry.BeaconFrame;
    frame->ElementCount = Bss->FrameLength;
    frame->pElements = const_cast<UCHAR *>(Bss->Frame);
    frame->MemoryInternallyAllocated = FALSE;
    entry.Optional.ProbeResponseFrame_IsPresent = Bss->ProbeResponse;
    entry.Optional.BeaconFrame_IsPresent = !Bss->ProbeResponse;
    entry.SignalInfo.RSSI = Bss->Bss.Rssi;
    /* Conventional RSSI-derived quality estimate; RSSI itself remains exact. */
    entry.SignalInfo.LinkQuality = Bss->Bss.Rssi <= -100 ? 0
                                   : Bss->Bss.Rssi >= -50
                                       ? 100
                                       : (ULONG)(2 * ((LONG)Bss->Bss.Rssi + 100));
    entry.ChannelInfo.ChannelNumber = Bss->Bss.Channel;
    entry.ChannelInfo.BandId = (WDI_BAND_ID)Bss->Bss.Band;
    entry.Optional.EntryAgeInfo_IsPresent = TRUE;
    entry.EntryAgeInfo.HostTimeStamp = Bss->SystemTime;
    entry.EntryAgeInfo.CachedInformation = Cached;
    entries.Optional.DeviceDescriptor_IsPresent = TRUE;
    entries.DeviceDescriptor.ElementCount = 1;
    entries.DeviceDescriptor.pElements = &entry;
    entries.DeviceDescriptor.MemoryInternallyAllocated = FALSE;
    NDIS_STATUS status = GenerateWdiIndicationBssEntryListFromIhv(
        &entries, sizeof(WDI_MESSAGE_HEADER), &context, Length, Message);
    if (status != NDIS_STATUS_SUCCESS)
        return STATUS_INSUFFICIENT_RESOURCES;
    WDI_MESSAGE_HEADER header = {PortId, 0, NDIS_STATUS_SUCCESS, WDI_TRANSACTION_ID_UNSOLICIT, 0};
    RtlCopyMemory(*Message, &header, sizeof(header));
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS WifiScanEncodeWindowsComplete(const CEN_SCAN_STATE *Scan, ULONG PeerVersion,
                                                  UCHAR **Message, ULONG *Length) {
    if (!Message || !Length)
        return STATUS_INVALID_PARAMETER;
    *Message = nullptr;
    *Length = 0;
    if (!Scan || Scan->Phase != CenScanDone || !Scan->TransactionId ||
        Scan->PortId == WDI_PORT_ID_ADAPTER || PeerVersion < WDI_VERSION_MIN_SUPPORTED ||
        PeerVersion > WDI_VERSION_LATEST)
        return STATUS_INVALID_PARAMETER;
    TLV_CONTEXT context = {0, PeerVersion};
    NDIS_STATUS status = GenerateWdiIndicationScanCompleteFromIhv(
        nullptr, sizeof(WDI_MESSAGE_HEADER), &context, Length, Message);
    if (status != NDIS_STATUS_SUCCESS)
        return STATUS_INSUFFICIENT_RESOURCES;
    NDIS_STATUS wifiStatus = NT_SUCCESS(Scan->Status)           ? NDIS_STATUS_SUCCESS
                             : Scan->Status == STATUS_CANCELLED ? NDIS_STATUS_REQUEST_ABORTED
                                                                : NDIS_STATUS_FAILURE;
    WDI_MESSAGE_HEADER header = {Scan->PortId, 0, wifiStatus, Scan->TransactionId, 0};
    RtlCopyMemory(*Message, &header, sizeof(header));
    return STATUS_SUCCESS;
}
extern "C" VOID WifiScanFreeWindowsMessage(UCHAR *Message) { FreeGenerated(Message); }
