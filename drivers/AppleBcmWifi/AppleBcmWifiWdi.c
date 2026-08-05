/* SPDX-License-Identifier: MIT */
/*
 * WDI command dispatch for the WiFiCx transport.
 *
 * Read AppleBcmWifiWdi.h first: it records where the TLV encoding comes from
 * (Microsoft's own WificxTLVGenParse.lib, linked, not transcribed), which
 * wlan/ model version pairs with WifiCx 1.2, and the M1/M3/M4 task lifecycle.
 *
 * IRQL DISCIPLINE -- the single most important constraint in this file
 * -------------------------------------------------------------------
 * EvtWifiDeviceSendCommand may run at up to DISPATCH_LEVEL. The only way to
 * reach the firmware is AppleBcmWifiHwIoctl, which is PASSIVE_LEVEL only (it
 * blocks on KeWaitForSingleObject for up to 2 s and may fall back to polling
 * the completion ring). Those two facts cannot be reconciled inline. So every
 * command that must talk to the chip is split:
 *
 *   - at dispatch time we parse, validate, and reserve the task slot, all of
 *     which is pure computation, then complete the M3 ("task started");
 *   - a WDFWORKITEM then runs the firmware half at PASSIVE_LEVEL and, if it
 *     fails, sends the M4 carrying the failure.
 *
 * That ordering is not a shortcut. It is what the model asks for: the M3
 * answers "did the task start", and the M4 answers "how did it end".
 *
 * WHAT IS AND IS NOT IMPLEMENTED
 * ------------------------------
 * Implemented end to end: WDI_TASK_SCAN, WDI_TASK_DISCONNECT,
 * WDI_TASK_DOT11_RESET, WDI_TASK_SET_RADIO_STATE, WDI_SET_ADAPTER_CONFIGURATION,
 * and WDI_TASK_CONNECT for OPEN networks.
 *
 * WDI_TASK_CONNECT for WPA2-PSK / WPA3-SAE is refused with
 * APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED, deliberately and visibly, for a
 * structural reason worth stating plainly: WDI_TASK_CONNECT carries no key
 * material. Windows runs the supplicant itself and delivers the derived keys
 * afterwards via WDI_SET_ADD_CIPHER_KEYS (29), with the EAPOL exchange going
 * over the normal data path. The connect sequence already in
 * AppleBcmWifiCore.c takes the opposite approach -- it sets sup_wpa=1 and
 * hands the PSK to the firmware's own offloaded supplicant, which is how
 * brcmfmac drives this part. Those two models cannot both be right on one
 * association, and picking one requires a live bring-up to see which key
 * indications the stack actually issues. Refusing loudly is the honest state;
 * silently starting a join that will never complete its handshake is not.
 */

#include "AppleBcmWifi.h"

#include <wlan/2.0/TlvGeneratorParser.hpp>

#define WDI_LOG(_level, _format, ...)                                         \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "AppleBcmWifi(wdi): " _format,   \
               __VA_ARGS__)

/* The escan payload does not fit in apple_bcm_wifi_iovar_op's 160-byte inline
 * payload, so the scan path builds into its own buffer. 1024 covers the
 * brcmf_escan_params_le head plus a full channel list plus four SSIDs. */
#define APPLE_BCM_WIFI_WDI_ESCAN_BUFFER 1024u

/* A synthesized beacon is a 24-byte 802.11 header, a 12-byte fixed body, and
 * the IE blob. brcmf_bss_info_le's ie_length is a UINT16, so this bound is
 * what the firmware can physically hand us. */
#define APPLE_BCM_WIFI_WDI_BEACON_BUFFER (36u + 65535u)

/* ==========================================================================
 * Naming helpers -- so a refusal is readable in a log without a decoder ring
 * ========================================================================== */

const char *
AppleBcmWifiWdiRefusalName(uint32_t Refusal)
{
    switch (Refusal) {
    case APPLE_BCM_WIFI_WDI_OK:
        return "ok";
    case APPLE_BCM_WIFI_WDI_UNIMPLEMENTED_MESSAGE:
        return "message-not-implemented";
    case APPLE_BCM_WIFI_WDI_FIRMWARE_NOT_READY:
        return "firmware-not-ready";
    case APPLE_BCM_WIFI_WDI_INPUT_TOO_SHORT:
        return "input-shorter-than-wdi-message-header";
    case APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED:
        return "tlv-parse-failed";
    case APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED:
        return "tlv-generate-failed";
    case APPLE_BCM_WIFI_WDI_OUTPUT_TOO_SHORT:
        return "output-buffer-too-short";
    case APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE:
        return "task-already-active";
    case APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED:
        return "firmware-command-failed";
    case APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS:
        return "unsupported-parameters";
    case APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED:
        return "indication-allocation-failed";
    case APPLE_BCM_WIFI_WDI_WRONG_IRQL:
        return "wrong-irql";
    case APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED:
        return "security-mode-needs-host-supplicant-keys";
    default:
        return "unknown-refusal";
    }
}

const char *
AppleBcmWifiWdiMessageName(uint16_t MessageId)
{
    switch (MessageId) {
    case WDI_TASK_SCAN:
        return "WDI_TASK_SCAN";
    case WDI_TASK_CONNECT:
        return "WDI_TASK_CONNECT";
    case WDI_TASK_DISCONNECT:
        return "WDI_TASK_DISCONNECT";
    case WDI_TASK_DOT11_RESET:
        return "WDI_TASK_DOT11_RESET";
    case WDI_TASK_SET_RADIO_STATE:
        return "WDI_TASK_SET_RADIO_STATE";
    case WDI_SET_ADAPTER_CONFIGURATION:
        return "WDI_SET_ADAPTER_CONFIGURATION";
    case WDI_ABORT_TASK:
        return "WDI_ABORT_TASK";
    case WDI_GET_BSS_ENTRY_LIST:
        return "WDI_GET_BSS_ENTRY_LIST";
    case WDI_SET_ADD_CIPHER_KEYS:
        return "WDI_SET_ADD_CIPHER_KEYS";
    case WDI_TASK_OPEN:
        return "WDI_TASK_OPEN";
    case WDI_TASK_CLOSE:
        return "WDI_TASK_CLOSE";
    default:
        return NULL;
    }
}

static VOID
WdiRecordRefusal(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
                 enum apple_bcm_wifi_wdi_refusal Refusal)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    const char *name = AppleBcmWifiWdiMessageName(MessageId);

    wdi->LastRefusal = (uint32_t)Refusal;
    wdi->LastRefusedMessageId = MessageId;
    wdi->CommandsRefused++;
    WDI_LOG(DPFLTR_WARNING_LEVEL,
            "refusing %s (id=%u): %s\n", name != NULL ? name : "unknown-message",
            MessageId, AppleBcmWifiWdiRefusalName((uint32_t)Refusal));
}

/* ==========================================================================
 * TLV context
 *
 * PeerVersion is what the library consults to choose between the versioned
 * container shapes the model declares (versionAdded/versionRemoved in
 * WiFiCxModel.xml). Getting it wrong does not fail loudly -- it silently
 * encodes an older or newer container -- so it is taken from
 * WifiDeviceGetOsWdiVersion and never invented.
 * ========================================================================== */

static VOID
WdiMakeTlvContext(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, TLV_CONTEXT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    Out->PeerVersion = Context->Wdi.PeerVersion;
    /* AllocationContext is ignored by our operator new (AppleBcmWifiWdiAlloc.cpp);
     * it exists for wdiwifi.sys to charge allocations to an NDIS handle. */
    Out->AllocationContext = 0;
}

/* ==========================================================================
 * Indications
 *
 * Every indication is a WDFMEMORY holding WDI_MESSAGE_HEADER + TLV blob. For
 * the completion indications the WiFiCx model declares the parameter type as
 * EmptyMessageStructureType (WDI_INDICATION_SCAN_COMPLETE_PARAMETERS,
 * ..._CONNECT_COMPLETE_..., ..._DISCONNECT_COMPLETE_..., and
 * ..._DOT11_RESET_COMPLETE_... are all typedefs of it in TlvGenerated_.hpp),
 * so those carry no TLVs at all and the result travels in header.Status.
 * ========================================================================== */

static VOID
WdiFillHeader(WDI_MESSAGE_HEADER *Header, UINT16 PortId, UINT32 TransactionId,
              NDIS_STATUS Status)
{
    RtlZeroMemory(Header, sizeof(*Header));
    Header->PortId = PortId;
    Header->Reserved = 0;
    Header->Status = Status;
    Header->TransactionId = TransactionId;
    Header->IhvSpecificId = 0;
}

/*
 * Send an indication whose entire content is the header.
 *
 * TransactionId semantics: a task-completion indication (M4) must quote the
 * M1's TransactionId; anything unsolicited must use
 * WDI_TRANSACTION_ID_UNSOLICIT (0). Callers pass whichever applies; this
 * function does not guess.
 *
 * THE ONE DELIBERATE JUDGEMENT CALL IN THIS FILE, FLAGGED SO IT IS CHEAP TO
 * REVERSE. What MessageId does an M4 carry -- the task command id, or the
 * matching completion-indication id? The two sources disagree:
 *
 *   - the WifiDeviceReceiveIndication DDI page says "set this value to the
 *     command message ID that the driver obtained from a previous call to
 *     WifiRequestGetMessageId", i.e. WDI_TASK_SCAN (4);
 *   - the header says an indication's id comes from the NDIS_STATUS code
 *     (dot11wificxintf.h, WDI_INDICATION_PREFIX 0x40050000), and defines a
 *     distinct WDI_INDICATION_SCAN_COMPLETE (60), WDI_INDICATION_CONNECT_COMPLETE
 *     (64) and WDI_INDICATION_DISCONNECT_COMPLETE (21) that would otherwise be
 *     dead constants. The same doc page also says to pass "a WDI header that
 *     contains the same message ID", which is impossible -- WDI_MESSAGE_HEADER
 *     has no MessageId field -- so that page is demonstrably loose here.
 *
 * This driver sends the INDICATION ids, because unsolicited indications have
 * no command to borrow an id from and must use them regardless, and a scheme
 * where completions alone are special is the less likely of the two.
 *
 * If a live bring-up shows the stack ignoring task completions, this is the
 * first thing to flip: change the three AppleBcmWifiWdiComplete* callers to
 * pass task.MessageId instead of the WDI_INDICATION_* constant. Nothing else
 * has to change.
 */
static NTSTATUS
WdiIndicateHeaderOnly(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
                      UINT16 PortId, UINT32 TransactionId, NDIS_STATUS Status)
{
    WDFMEMORY memory = NULL;
    WDI_MESSAGE_HEADER *header = NULL;
    NTSTATUS status;

    status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPoolNx,
                             APPLE_BCM_WIFI_POOL_TAG,
                             sizeof(WDI_MESSAGE_HEADER), &memory,
                             (PVOID *)&header);
    if (!NT_SUCCESS(status)) {
        WdiRecordRefusal(Context, MessageId,
                         APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED);
        return status;
    }

    WdiFillHeader(header, PortId, TransactionId, Status);
    WifiDeviceReceiveIndication(Context->Device, MessageId, memory);
    Context->Wdi.IndicationsSent++;
    WdfObjectDelete(memory);
    WDI_LOG(DPFLTR_INFO_LEVEL,
            "indication id=%u port=0x%04x transaction=%u status=0x%08lx\n",
            MessageId, PortId, TransactionId, (ULONG)Status);
    return STATUS_SUCCESS;
}

/*
 * Send an indication whose payload was produced by Microsoft's TLV generator.
 *
 * The generator is asked to reserve sizeof(WDI_MESSAGE_HEADER) bytes at the
 * front of its own buffer; we then stamp the header into that reservation and
 * hand the whole thing over. This is exactly what ReservedHeaderLength is for,
 * and it is why no copy or second allocation is needed to prepend the header.
 * The buffer belongs to the library, so it must be released with
 * FreeGenerated() and cannot be handed to WDFMEMORY directly -- we copy once
 * into a WDFMEMORY because WifiDeviceReceiveIndication takes ownership of the
 * handle's lifetime semantics, not of a raw pointer.
 */
static NTSTATUS
WdiIndicateGenerated(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
                     UINT16 PortId, UINT32 TransactionId, NDIS_STATUS Status,
                     UINT8 *GeneratedBuffer, ULONG GeneratedLength)
{
    WDFMEMORY memory = NULL;
    PVOID target = NULL;
    NTSTATUS status;

    if (GeneratedBuffer == NULL ||
        GeneratedLength < sizeof(WDI_MESSAGE_HEADER)) {
        WdiRecordRefusal(Context, MessageId,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        return STATUS_INVALID_BUFFER_SIZE;
    }

    /* Stamp the header into the space the generator reserved for us. */
    WdiFillHeader((WDI_MESSAGE_HEADER *)GeneratedBuffer, PortId, TransactionId,
                  Status);

    status = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPoolNx,
                             APPLE_BCM_WIFI_POOL_TAG, GeneratedLength, &memory,
                             &target);
    if (!NT_SUCCESS(status)) {
        WdiRecordRefusal(Context, MessageId,
                         APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED);
        return status;
    }
    RtlCopyMemory(target, GeneratedBuffer, GeneratedLength);

    WifiDeviceReceiveIndication(Context->Device, MessageId, memory);
    Context->Wdi.IndicationsSent++;
    WdfObjectDelete(memory);
    WDI_LOG(DPFLTR_INFO_LEVEL,
            "indication id=%u port=0x%04x transaction=%u bytes=%lu\n",
            MessageId, PortId, TransactionId, GeneratedLength);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * M3 completion helpers
 *
 * WifiRequestComplete's BytesWritten INCLUDES the WDI_MESSAGE_HEADER. Every
 * task in this driver has an EmptyMessageStructureType results type in the
 * WiFiCx model, so every M3 here is exactly sizeof(WDI_MESSAGE_HEADER) bytes.
 * ========================================================================== */

static VOID
WdiCompleteHeaderOnly(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                      WIFIREQUEST Request, PVOID Buffer, UINT OutputLength,
                      UINT16 PortId, UINT32 TransactionId,
                      NDIS_STATUS WifiStatus)
{
    if (Buffer == NULL || OutputLength < sizeof(WDI_MESSAGE_HEADER)) {
        /* Documented bytes-needed path: say how much is required and fail with
         * STATUS_BUFFER_OVERFLOW rather than truncating. */
        WifiRequestSetBytesNeeded(Request, (UINT)sizeof(WDI_MESSAGE_HEADER));
        WdiRecordRefusal(Context, 0, APPLE_BCM_WIFI_WDI_OUTPUT_TOO_SHORT);
        WifiRequestComplete(Request, STATUS_BUFFER_OVERFLOW, 0);
        return;
    }

    WdiFillHeader((WDI_MESSAGE_HEADER *)Buffer, PortId, TransactionId,
                  WifiStatus);
    WifiRequestComplete(Request, STATUS_SUCCESS,
                        (UINT)sizeof(WDI_MESSAGE_HEADER));
}

/* Refuse a command, but still give the caller a well-formed response header so
 * the failure is attributable on both status channels. */
static VOID
WdiRefuse(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
          UINT16 MessageId, PVOID Buffer, UINT OutputLength, UINT16 PortId,
          UINT32 TransactionId, enum apple_bcm_wifi_wdi_refusal Refusal,
          NTSTATUS NtStatus)
{
    WdiRecordRefusal(Context, MessageId, Refusal);

    if (Buffer != NULL && OutputLength >= sizeof(WDI_MESSAGE_HEADER)) {
        WdiFillHeader((WDI_MESSAGE_HEADER *)Buffer, PortId, TransactionId,
                      NDIS_STATUS_FAILURE);
        WifiRequestComplete(Request, NtStatus,
                            (UINT)sizeof(WDI_MESSAGE_HEADER));
        return;
    }
    WifiRequestComplete(Request, NtStatus, 0);
}

/* ==========================================================================
 * Task slots
 * ========================================================================== */

static BOOLEAN
WdiTaskClaim(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
             PAPPLE_BCM_WIFI_WDI_TASK Task, UINT16 MessageId, UINT16 PortId,
             UINT32 TransactionId)
{
    KIRQL irql;
    BOOLEAN claimed = FALSE;

    KeAcquireSpinLock(&Context->WdiLock, &irql);
    if (Task->MessageId == 0) {
        Task->MessageId = MessageId;
        Task->PortId = PortId;
        Task->TransactionId = TransactionId;
        claimed = TRUE;
    }
    KeReleaseSpinLock(&Context->WdiLock, irql);
    return claimed;
}

/*
 * Release the slot and return what it held, atomically.
 *
 * ExpectedMessageId is not decoration: the connect slot is shared by CONNECT,
 * DISCONNECT and DOT11_RESET, and firmware events are not labelled with the
 * task that provoked them. Releasing unconditionally would let a link-down
 * arriving during a connect close a disconnect task that was never started,
 * and quote its transaction id back to the stack. Pass 0 to release whatever
 * is there.
 *
 * A zero MessageId in the returned copy means nothing matching was
 * outstanding, and the caller must not send an M4.
 */
static APPLE_BCM_WIFI_WDI_TASK
WdiTaskRelease(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
               PAPPLE_BCM_WIFI_WDI_TASK Task, UINT16 ExpectedMessageId)
{
    APPLE_BCM_WIFI_WDI_TASK previous;
    KIRQL irql;

    RtlZeroMemory(&previous, sizeof(previous));
    KeAcquireSpinLock(&Context->WdiLock, &irql);
    if (Task->MessageId != 0 &&
        (ExpectedMessageId == 0 || Task->MessageId == ExpectedMessageId)) {
        previous = *Task;
        Task->MessageId = 0;
        Task->PortId = 0;
        Task->TransactionId = 0;
    }
    KeReleaseSpinLock(&Context->WdiLock, irql);
    return previous;
}

/* ==========================================================================
 * SCAN
 * ========================================================================== */

/*
 * Translate the parsed WDI scan parameters into the portable escan request.
 * Everything here is pure computation on already-parsed data; no firmware
 * contact, so it is safe at DISPATCH_LEVEL.
 */
static VOID
WdiBuildScanRequest(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                    const WDI_SCAN_PARAMETERS *Parsed,
                    struct apple_bcm_wifi_scan_request *Request)
{
    uint32_t i;

    RtlZeroMemory(Request, sizeof(*Request));
    Request->sync_id = ++Context->Wdi.ScanSyncId;
    /* Active scan unless the caller asked for a specific BSSID only. WDI's
     * WDI_SCAN_PARAMETERS carries no explicit active/passive flag; brcmfmac
     * likewise always issues an active escan for a host-requested scan and
     * lets regulatory rules force passive per channel. */
    Request->active = 1;
    RtlCopyMemory(Request->bssid, Parsed->BSSID.Address,
                  sizeof(Request->bssid));

    for (i = 0; i < Parsed->SSIDList.ElementCount &&
                Request->ssid_count < APPLE_BCM_WIFI_SCAN_MAX_SSIDS;
         i++) {
        const struct ArrayOfElementsOfUINT8 *ssid =
            &Parsed->SSIDList.pElements[i];
        uint8_t length;

        if (ssid->pElements == NULL || ssid->ElementCount == 0) {
            continue; /* wildcard entry; the escan default already covers it */
        }
        if (ssid->ElementCount > 32) {
            continue; /* not a legal SSID; skip rather than truncate */
        }
        length = (uint8_t)ssid->ElementCount;
        Request->ssids[Request->ssid_count].length = length;
        RtlCopyMemory(Request->ssids[Request->ssid_count].ssid, ssid->pElements,
                      length);
        Request->ssid_count++;
    }

    /* Channel list left empty on purpose: zero means "firmware default", i.e.
     * every channel the regulatory domain allows. WDI's BandChannelList is
     * optional and the driver has no reason to narrow a host-requested scan. */
    Request->channel_count = 0;
}

/* PASSIVE_LEVEL half of a scan: push the escan request at the firmware. */
static NTSTATUS
WdiScanSubmit(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
              const struct apple_bcm_wifi_scan_request *Request)
{
    /* Name and its NUL, exactly as brcmf_fil_iovar_data_set frames it. */
    static const char escanIovarName[] = "escan";
    UINT8 *payload;
    size_t length;
    NTSTATUS status;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    payload = (UINT8 *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                       APPLE_BCM_WIFI_WDI_ESCAN_BUFFER,
                                       APPLE_BCM_WIFI_POOL_TAG);
    if (payload == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * AppleBcmWifiBuildEscanRequest emits the brcmf_escan_params_le ONLY; the
     * iovar name is the caller's job (see its contract in
     * AppleBcmWifiScanCore.h). A BRCMF_C_SET_VAR payload is the NUL-terminated
     * iovar name followed immediately by the value, so the name goes down
     * first and the parameters are built directly after it -- getting this
     * wrong would hand the firmware a parameter block interpreted as an iovar
     * name, which fails in a way that looks like a scan that never starts.
     */
    RtlCopyMemory(payload, escanIovarName, sizeof(escanIovarName));
    length = AppleBcmWifiBuildEscanRequest(
        Request, payload + sizeof(escanIovarName),
        APPLE_BCM_WIFI_WDI_ESCAN_BUFFER - sizeof(escanIovarName));
    if (length == 0) {
        ExFreePool(payload);
        WDI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "escan request builder refused the parameters; the scan is "
                "not being sent to firmware\n");
        return STATUS_INVALID_PARAMETER;
    }
    length += sizeof(escanIovarName);

    status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_VAR, payload,
                                 (uint16_t)length, NULL, 0, NULL);
    ExFreePool(payload);
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "escan iovar failed 0x%08lx; firmware never started the scan, "
                "so the scan-complete indication will report failure\n",
                status);
    }
    return status;
}

/* ==========================================================================
 * Firmware event -> WDI indication
 *
 * These run from the completion DPC at DISPATCH_LEVEL, which
 * WifiDeviceReceiveIndication explicitly permits. The escan payload buffer is
 * reposted to firmware the moment we return, so everything needed is consumed
 * synchronously here.
 * ========================================================================== */

/*
 * One escan result -> one WDI_INDICATION_BSS_ENTRY_LIST.
 *
 * WDI wants a whole 802.11 beacon or probe-response frame per BSS entry;
 * Broadcom gives us the fixed fields plus a raw IE blob. The frame is therefore
 * synthesized (AppleBcmWifiBuildBeaconFrame) rather than forwarded, which is
 * the one place in this path where bytes are manufactured rather than relayed.
 * It is host-tested byte-for-byte in AppleBcmWifiScanCoreTests.c.
 */
VOID
AppleBcmWifiWdiIndicateScanResult(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  const uint8_t *Payload, size_t Length)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    struct apple_bcm_wifi_bss bss;
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS params;
    struct ArrayOfElementsOfWDI_BSS_ENTRY_CONTAINER entryArray;
    WDI_BSS_ENTRY_CONTAINER entry;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    UINT8 *frame = NULL;
    size_t frameLength;
    uint32_t syncId = 0;
    uint16_t bssCount = 0;
    NDIS_STATUS ndisStatus;
    UINT16 portId;

    if (wdi->ScanTask.MessageId == 0) {
        /* No scan outstanding. Firmware still reports escan results after an
         * abort; dropping them is correct, but say so rather than silently
         * discarding, because "results arrive but nothing appears in the UI"
         * and "no results arrive at all" are very different bugs. */
        WDI_LOG(DPFLTR_INFO_LEVEL, "%s",
                "escan result with no scan task outstanding; dropped\n");
        return;
    }
    portId = wdi->ScanTask.PortId;

    if (!AppleBcmWifiParseEscanResult(Payload, Length, &syncId, &bssCount,
                                      &bss)) {
        WDI_LOG(DPFLTR_WARNING_LEVEL,
                "escan result payload rejected by the parser (%zu bytes); "
                "not indicating it\n", Length);
        return;
    }
    if (syncId != wdi->ScanSyncId) {
        WDI_LOG(DPFLTR_INFO_LEVEL,
                "escan result sync-id %lu is stale (current %lu); dropped\n",
                (ULONG)syncId, (ULONG)wdi->ScanSyncId);
        return;
    }

    frame = (UINT8 *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                     APPLE_BCM_WIFI_WDI_BEACON_BUFFER,
                                     APPLE_BCM_WIFI_POOL_TAG);
    if (frame == NULL) {
        WdiRecordRefusal(Context, WDI_INDICATION_BSS_ENTRY_LIST,
                         APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED);
        return;
    }
    frameLength = AppleBcmWifiBuildBeaconFrame(&bss, frame,
                                               APPLE_BCM_WIFI_WDI_BEACON_BUFFER);
    if (frameLength == 0) {
        ExFreePool(frame);
        WDI_LOG(DPFLTR_WARNING_LEVEL, "%s",
                "beacon synthesis refused this BSS; not indicating it\n");
        return;
    }

    RtlZeroMemory(&params, sizeof(params));
    RtlZeroMemory(&entry, sizeof(entry));
    RtlZeroMemory(&entryArray, sizeof(entryArray));

    RtlCopyMemory(entry.BSSID.Address, bss.bssid, sizeof(entry.BSSID.Address));
    entry.Optional.BeaconFrame_IsPresent = 1;
    entry.BeaconFrame.ElementCount = (UINT32)frameLength;
    entry.BeaconFrame.pElements = frame;
    entry.BeaconFrame.MemoryInternallyAllocated = FALSE;
    entry.SignalInfo.RSSI = bss.rssi_dbm;
    entry.SignalInfo.LinkQuality = 0;
    entry.ChannelInfo.ChannelNumber = (WDI_CHANNEL_NUMBER)bss.channel_number;
    entry.ChannelInfo.BandId = (bss.band_ghz == 2)
                                   ? WDI_BAND_ID_2400
                                   : ((bss.band_ghz == 6) ? WDI_BAND_ID_6000
                                                          : WDI_BAND_ID_5000);

    entryArray.ElementCount = 1;
    entryArray.pElements = &entry;
    entryArray.MemoryInternallyAllocated = FALSE;
    params.Optional.DeviceDescriptor_IsPresent = 1;
    params.DeviceDescriptor = entryArray;

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationBssEntryList(
        &params, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        ExFreePool(frame);
        WdiRecordRefusal(Context, WDI_INDICATION_BSS_ENTRY_LIST,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "GenerateWdiIndicationBssEntryList failed 0x%08lx\n",
                (ULONG)ndisStatus);
        return;
    }

    /* Scan-result indications are unsolicited: TransactionId must be 0, not
     * the scan task's id. Only the SCAN_COMPLETE M4 quotes the M1's id. */
    (VOID)WdiIndicateGenerated(Context, WDI_INDICATION_BSS_ENTRY_LIST, portId,
                               WDI_TRANSACTION_ID_UNSOLICIT,
                               NDIS_STATUS_SUCCESS, generated, generatedLength);
    wdi->BssEntriesReported++;
    wdi->ScanReportCount++;

    FreeGenerated(generated);
    ExFreePool(frame);
}

/* Firmware says the escan finished (or aborted): close the scan task. */
VOID
AppleBcmWifiWdiCompleteScan(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            BOOLEAN Success)
{
    APPLE_BCM_WIFI_WDI_TASK task =
        WdiTaskRelease(Context, &Context->Wdi.ScanTask, WDI_TASK_SCAN);

    if (task.MessageId == 0) {
        return; /* nothing outstanding; a duplicate completion event */
    }
    WDI_LOG(DPFLTR_INFO_LEVEL,
            "scan complete: %lu BSS entries indicated, success=%d\n",
            (ULONG)Context->Wdi.ScanReportCount, Success ? 1 : 0);
    Context->Wdi.ScanReportCount = 0;
    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_SCAN_COMPLETE,
                                task.PortId, task.TransactionId,
                                Success ? NDIS_STATUS_SUCCESS
                                        : NDIS_STATUS_FAILURE);
}

/* ==========================================================================
 * CONNECT / DISCONNECT event bridge
 * ========================================================================== */

VOID
AppleBcmWifiWdiCompleteConnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               BOOLEAN Success)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    APPLE_BCM_WIFI_WDI_TASK task;
    WDI_INDICATION_ASSOCIATION_RESULT_LIST assocList;
    WDI_ASSOCIATION_RESULT_CONTAINER assoc;
    struct ArrayOfElementsOfWDI_ASSOCIATION_RESULT_CONTAINER assocArray;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    NDIS_STATUS ndisStatus;

    task = WdiTaskRelease(Context, &wdi->ConnectTask, WDI_TASK_CONNECT);
    if (task.MessageId == 0) {
        return; /* no connect outstanding; this event belongs to something else */
    }

    /*
     * The model requires the per-BSS association result BEFORE the
     * CONNECT_COMPLETE M4, for both successful and failed attempts. Sending
     * only the M4 leaves the stack without a reason for a failure and without
     * negotiated cipher/AKM state for a success.
     */
    RtlZeroMemory(&assocList, sizeof(assocList));
    RtlZeroMemory(&assoc, sizeof(assoc));
    RtlZeroMemory(&assocArray, sizeof(assocArray));

    RtlCopyMemory(assoc.BSSID.Address, wdi->ConnectBssid,
                  sizeof(assoc.BSSID.Address));
    assoc.AssociationResultParameters.AssociationStatus =
        Success ? WDI_ASSOC_STATUS_SUCCESS : WDI_ASSOC_STATUS_FAILURE;
    assoc.AssociationResultParameters.StatusCode = Success ? 0u : 1u;
    assoc.AssociationResultParameters.ReAssociation = FALSE;
    /*
     * REPORT WHAT WAS ACTUALLY NEGOTIATED, AND GATE THE PORT (0.32.0.0).
     *
     * Both of these were hard-coded for the open-network-only era and both
     * are wrong for WPA2:
     *
     *   - the cipher triplet said NONE, so the stack would have believed an
     *     encrypted BSS was open;
     *   - PortAuthorized was TRUE on every success. For a secured network the
     *     port is NOT authorized at association time: the 4-way handshake has
     *     not run, no keys exist, and only EAPOL may cross. Declaring it
     *     authorized invites the stack to send data frames that firmware
     *     cannot encrypt.
     *
     * For WPA2 the port is opened later, when WDI_SET_ADD_CIPHER_KEYS has
     * installed the keys -- see WdiHandleAddCipherKeys().
     */
    if (wdi->ConnectSecurity ==
        (uint8_t)APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST) {
        assoc.AssociationResultParameters.AuthAlgorithm =
            WDI_AUTH_ALGO_RSNA_PSK;
        assoc.AssociationResultParameters.UnicastCipherAlgorithm =
            WDI_CIPHER_ALGO_CCMP;
        assoc.AssociationResultParameters.MulticastDataCipherAlgorithm =
            WDI_CIPHER_ALGO_CCMP;
        assoc.AssociationResultParameters.MulticastMgmtCipherAlgorithm =
            WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.PortAuthorized = FALSE;
    } else {
        assoc.AssociationResultParameters.AuthAlgorithm =
            WDI_AUTH_ALGO_80211_OPEN;
        assoc.AssociationResultParameters.UnicastCipherAlgorithm =
            WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.MulticastDataCipherAlgorithm =
            WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.MulticastMgmtCipherAlgorithm =
            WDI_CIPHER_ALGO_NONE;
        assoc.AssociationResultParameters.PortAuthorized =
            Success ? TRUE : FALSE;
    }

    assocArray.ElementCount = 1;
    assocArray.pElements = &assoc;
    assocArray.MemoryInternallyAllocated = FALSE;
    assocList.AssociationResults = assocArray;

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationAssociationResult(
        &assocList, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        (VOID)WdiIndicateGenerated(Context, WDI_INDICATION_ASSOCIATION_RESULT,
                                   task.PortId, WDI_TRANSACTION_ID_UNSOLICIT,
                                   NDIS_STATUS_SUCCESS, generated,
                                   generatedLength);
        FreeGenerated(generated);
    } else {
        WdiRecordRefusal(Context, WDI_INDICATION_ASSOCIATION_RESULT,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "GenerateWdiIndicationAssociationResult failed 0x%08lx; the "
                "stack will see the connect completion with no association "
                "detail\n", (ULONG)ndisStatus);
    }

    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_CONNECT_COMPLETE,
                                task.PortId, task.TransactionId,
                                Success ? NDIS_STATUS_SUCCESS
                                        : NDIS_STATUS_FAILURE);
}

VOID
AppleBcmWifiWdiCompleteDisconnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    APPLE_BCM_WIFI_WDI_TASK task;

    WDI_INDICATION_DISASSOCIATION_PARAMETERS disassoc;
    TLV_CONTEXT tlv;
    UINT8 *generated = NULL;
    ULONG generatedLength = 0;
    NDIS_STATUS ndisStatus;

    task = WdiTaskRelease(Context, &wdi->ConnectTask, WDI_TASK_DISCONNECT);
    if (task.MessageId == 0) {
        return;
    }

    /*
     * The model requires the unsolicited DISASSOCIATION before the
     * DISCONNECT_COMPLETE M4, and requires per-peer state to be gone by then.
     * Sending only the M4 leaves the stack believing the peer may still be
     * associated.
     */
    RtlZeroMemory(&disassoc, sizeof(disassoc));
    RtlCopyMemory(disassoc.DisconnectIndicationParameters.MacAddress.Address,
                  wdi->ConnectBssid,
                  sizeof(disassoc.DisconnectIndicationParameters.MacAddress
                             .Address));

    WdiMakeTlvContext(Context, &tlv);
    ndisStatus = GenerateWdiIndicationDisassociation(
        &disassoc, (ULONG)sizeof(WDI_MESSAGE_HEADER), &tlv, &generatedLength,
        &generated);
    if (ndisStatus == NDIS_STATUS_SUCCESS) {
        (VOID)WdiIndicateGenerated(Context, WDI_INDICATION_DISASSOCIATION,
                                   task.PortId, WDI_TRANSACTION_ID_UNSOLICIT,
                                   NDIS_STATUS_SUCCESS, generated,
                                   generatedLength);
        FreeGenerated(generated);
    } else {
        WdiRecordRefusal(Context, WDI_INDICATION_DISASSOCIATION,
                         APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED);
    }

    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_DISCONNECT_COMPLETE,
                                task.PortId, task.TransactionId,
                                NDIS_STATUS_SUCCESS);
}

VOID
AppleBcmWifiWdiCompleteDot11Reset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  BOOLEAN Success)
{
    APPLE_BCM_WIFI_WDI_TASK task =
        WdiTaskRelease(Context, &Context->Wdi.ConnectTask, WDI_TASK_DOT11_RESET);

    if (task.MessageId == 0) {
        return;
    }
    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_DOT11_RESET_COMPLETE,
                                task.PortId, task.TransactionId,
                                Success ? NDIS_STATUS_SUCCESS
                                        : NDIS_STATUS_FAILURE);
}

/* ==========================================================================
 * Deferred (PASSIVE_LEVEL) command execution
 * ========================================================================== */

typedef struct _APPLE_BCM_WIFI_WDI_WORK_CONTEXT {
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Device;
    UINT16 MessageId;
    struct apple_bcm_wifi_scan_request ScanRequest;
    struct apple_bcm_wifi_iovar_op Ops[APPLE_BCM_WIFI_CONNECT_MAX_OPS];
    size_t OpCount;
} APPLE_BCM_WIFI_WDI_WORK_CONTEXT, *PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BCM_WIFI_WDI_WORK_CONTEXT,
                                   AppleBcmWifiWdiGetWorkContext)

static VOID
AppleBcmWifiWdiEvtWorkItem(WDFWORKITEM WorkItem)
{
    PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT work =
        AppleBcmWifiWdiGetWorkContext(WorkItem);
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = work->Device;
    NTSTATUS status;

    switch (work->MessageId) {
    case WDI_TASK_SCAN:
        status = WdiScanSubmit(context, &work->ScanRequest);
        if (!NT_SUCCESS(status)) {
            /* The M3 already told the stack the scan started, so the only way
             * to report this is the M4. */
            AppleBcmWifiWdiCompleteScan(context, FALSE);
        }
        break;

    case WDI_TASK_CONNECT:
    case WDI_TASK_DISCONNECT:
    case WDI_TASK_DOT11_RESET:
        status = AppleBcmWifiHwRunIovarOps(context, work->Ops, work->OpCount);
        if (!NT_SUCCESS(status)) {
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "firmware command sequence for %s failed 0x%08lx\n",
                    AppleBcmWifiWdiMessageName(work->MessageId), status);
            if (work->MessageId == WDI_TASK_CONNECT) {
                AppleBcmWifiWdiCompleteConnect(context, FALSE);
            } else if (work->MessageId == WDI_TASK_DISCONNECT) {
                AppleBcmWifiWdiCompleteDisconnect(context);
            }
            if (work->MessageId == WDI_TASK_DOT11_RESET) {
                AppleBcmWifiWdiCompleteDot11Reset(context, FALSE);
            }
        } else if (work->MessageId == WDI_TASK_DISCONNECT) {
            /* Firmware acknowledges a disassoc synchronously; there is no
             * separate completion event to wait for. */
            AppleBcmWifiWdiCompleteDisconnect(context);
        } else if (work->MessageId == WDI_TASK_DOT11_RESET) {
            AppleBcmWifiWdiCompleteDot11Reset(context, TRUE);
        }
        break;

    default:
        break;
    }

    WdfObjectDelete(WorkItem);
}

static NTSTATUS
WdiQueueWork(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, UINT16 MessageId,
             const struct apple_bcm_wifi_scan_request *ScanRequest,
             const struct apple_bcm_wifi_iovar_op *Ops, size_t OpCount)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_WORKITEM_CONFIG config;
    WDFWORKITEM workItem = NULL;
    PAPPLE_BCM_WIFI_WDI_WORK_CONTEXT work;
    NTSTATUS status;

    if (OpCount > APPLE_BCM_WIFI_CONNECT_MAX_OPS) {
        return STATUS_INVALID_PARAMETER;
    }

    WDF_WORKITEM_CONFIG_INIT(&config, AppleBcmWifiWdiEvtWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_BCM_WIFI_WDI_WORK_CONTEXT);
    attributes.ParentObject = Context->Device;

    status = WdfWorkItemCreate(&config, &attributes, &workItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    work = AppleBcmWifiWdiGetWorkContext(workItem);
    RtlZeroMemory(work, sizeof(*work));
    work->Device = Context;
    work->MessageId = MessageId;
    if (ScanRequest != NULL) {
        work->ScanRequest = *ScanRequest;
    }
    if (Ops != NULL && OpCount != 0) {
        RtlCopyMemory(work->Ops, Ops, OpCount * sizeof(Ops[0]));
        work->OpCount = OpCount;
    }

    WdfWorkItemEnqueue(workItem);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Per-message handlers
 * ========================================================================== */

static VOID
WdiHandleScan(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
              PVOID Buffer, UINT InputLength, UINT OutputLength, UINT16 PortId,
              UINT32 TransactionId)
{
    WDI_SCAN_PARAMETERS parsed;
    struct apple_bcm_wifi_scan_request scanRequest;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;

    RtlZeroMemory(&parsed, sizeof(parsed));
    WdiMakeTlvContext(Context, &tlv);

    ndisStatus = ParseWdiTaskScan(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "ParseWdiTaskScan failed 0x%08lx over %u TLV bytes\n",
                (ULONG)ndisStatus,
                (UINT)(InputLength - sizeof(WDI_MESSAGE_HEADER)));
        WdiRefuse(Context, Request, WDI_TASK_SCAN, Buffer, OutputLength, PortId,
                  TransactionId, APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    WdiBuildScanRequest(Context, &parsed, &scanRequest);
    CleanupParsedWdiTaskScan(&parsed);

    if (!WdiTaskClaim(Context, &Context->Wdi.ScanTask, WDI_TASK_SCAN, PortId,
                      TransactionId)) {
        WdiRefuse(Context, Request, WDI_TASK_SCAN, Buffer, OutputLength, PortId,
                  TransactionId, APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE,
                  STATUS_DEVICE_BUSY);
        return;
    }

    status = WdiQueueWork(Context, WDI_TASK_SCAN, &scanRequest, NULL, 0);
    if (!NT_SUCCESS(status)) {
        (VOID)WdiTaskRelease(Context, &Context->Wdi.ScanTask, WDI_TASK_SCAN);
        WdiRefuse(Context, Request, WDI_TASK_SCAN, Buffer, OutputLength, PortId,
                  TransactionId, APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED,
                  status);
        return;
    }

    /* M3: the task has started. Results follow as BSS_ENTRY_LIST indications
     * and the outcome as the SCAN_COMPLETE M4. */
    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

static VOID
WdiHandleConnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
                 PVOID Buffer, UINT InputLength, UINT OutputLength,
                 UINT16 PortId, UINT32 TransactionId)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;
    WDI_TASK_CONNECT_PARAMETERS parsed;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_CONNECT_MAX_OPS];
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    const struct ArrayOfElementsOfUINT8 *ssid = NULL;
    uint8_t bssid[6];
    int haveBssid = 0;
    size_t opCount;
    UINT32 i;
    enum apple_bcm_wifi_security security = APPLE_BCM_WIFI_SECURITY_OPEN;

    RtlZeroMemory(&parsed, sizeof(parsed));
    RtlZeroMemory(bssid, sizeof(bssid));
    WdiMakeTlvContext(Context, &tlv);

    ndisStatus = ParseWdiTaskConnect(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WDI_LOG(DPFLTR_ERROR_LEVEL, "ParseWdiTaskConnect failed 0x%08lx\n",
                (ULONG)ndisStatus);
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId, APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    if (parsed.ConnectParameters.SSIDList.ElementCount > 0 &&
        parsed.ConnectParameters.SSIDList.pElements != NULL) {
        ssid = &parsed.ConnectParameters.SSIDList.pElements[0];
    }
    if (ssid == NULL || ssid->pElements == NULL || ssid->ElementCount == 0 ||
        ssid->ElementCount > 32) {
        CleanupParsedWdiTaskConnect(&parsed);
        WDI_LOG(DPFLTR_ERROR_LEVEL, "%s",
                "connect parameters carry no usable SSID\n");
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    /* Take the first preferred BSS entry as the join target, if the host gave
     * one. brcmfmac does the same: a BSSID narrows the join, its absence means
     * "any BSS with this SSID". */
    if (parsed.PreferredBSSEntryList.ElementCount > 0 &&
        parsed.PreferredBSSEntryList.pElements != NULL) {
        RtlCopyMemory(bssid,
                      parsed.PreferredBSSEntryList.pElements[0].BSSID.Address,
                      sizeof(bssid));
        haveBssid = 1;
    }

    /*
     * ==================================================================
     * SECURITY. THE HOST-SUPPLICANT MODEL, IMPLEMENTED (0.32.0.0).
     * ==================================================================
     *
     * This used to refuse every cipher except NONE, which contradicted the
     * station capabilities this same file publishes: WdiPublishCapabilities()
     * advertises {DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP}, so the
     * stack offered the user every WPA2 network in range and the join was
     * then refused by name. That is worse than not supporting WPA2 at all --
     * it is a guaranteed failure the user is invited to trigger.
     *
     * WDI carries NO key material here (the container is selectors only), so
     * there is nothing to give firmware but the cipher and the AKM. Keys
     * arrive later in WDI_SET_ADD_CIPHER_KEYS and are programmed by
     * WdiHandleAddCipherKeys() below.
     *
     * Only CCMP is accepted. TKIP, WEP and the GCMP/BIP family are refused by
     * name: this driver has a wire encoding for them (the algo constants are
     * real) but no way to have tested any of it, and TKIP additionally needs
     * the MIC-key swap at cfg80211.c:2624-2634 which is not implemented here.
     */
    for (i = 0;
         i < parsed.ConnectParameters.UnicastCipherAlgorithms.ElementCount;
         i++) {
        WDI_CIPHER_ALGORITHM algorithm =
            parsed.ConnectParameters.UnicastCipherAlgorithms.pElements[i];

        if (algorithm == WDI_CIPHER_ALGO_NONE)
            continue;
        if (algorithm == WDI_CIPHER_ALGO_CCMP) {
            security = APPLE_BCM_WIFI_SECURITY_WPA2_PSK_HOST;
            continue;
        }
        CleanupParsedWdiTaskConnect(&parsed);
        WDI_LOG(DPFLTR_WARNING_LEVEL,
                "connect asks for unicast cipher 0x%08lx; this driver "
                "implements CCMP (WPA2-PSK with the Windows host supplicant) "
                "and open networks only\n", (ULONG)algorithm);
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED,
                  STATUS_NOT_SUPPORTED);
        return;
    }

    wdi->ConnectSsidLength = (uint8_t)ssid->ElementCount;
    RtlCopyMemory(wdi->ConnectSsid, ssid->pElements, wdi->ConnectSsidLength);
    RtlCopyMemory(wdi->ConnectBssid, bssid, sizeof(wdi->ConnectBssid));
    wdi->ConnectSecurity = (uint8_t)security;

    opCount = AppleBcmWifiBuildConnectSequence(
        wdi->ConnectSsid, wdi->ConnectSsidLength, bssid, haveBssid, security,
        NULL, 0, ops, APPLE_BCM_WIFI_CONNECT_MAX_OPS);
    CleanupParsedWdiTaskConnect(&parsed);

    if (opCount == 0) {
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    if (!WdiTaskClaim(Context, &wdi->ConnectTask, WDI_TASK_CONNECT, PortId,
                      TransactionId)) {
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE, STATUS_DEVICE_BUSY);
        return;
    }

    status = WdiQueueWork(Context, WDI_TASK_CONNECT, NULL, ops, opCount);
    if (!NT_SUCCESS(status)) {
        (VOID)WdiTaskRelease(Context, &wdi->ConnectTask, 0);
        WdiRefuse(Context, Request, WDI_TASK_CONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "connect started: %u-byte SSID, bssid-specified=%d, %zu firmware "
            "ops\n", wdi->ConnectSsidLength, haveBssid, opCount);
    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}


/*
 * ==========================================================================
 * WDI_SET_ADD_CIPHER_KEYS -- the host supplicant's key push. (0.32.0.0)
 * ==========================================================================
 *
 * Windows runs the 4-way handshake itself and delivers the derived keys here.
 * Each container carries a key type (pairwise or group), an algorithm, the
 * key bytes in a per-algorithm blob, and optionally a peer MAC and a 6-byte
 * receive sequence count. They become "wsec_key" iovars; the byte layout and
 * the pairwise/group conventions are in AppleBcmWifiCore.h.
 *
 * ORDERING, WHICH IS THE PART THAT IS EASY TO GET WRONG. brcmfmac calls
 * brcmf_netdev_wait_pend8021x() before EVERY key write (cfg80211.c:569,
 * counter maintained at core.c:358-359 and :556-559): it blocks until every
 * in-flight EAPOL frame has been TX-completed. The reason is concrete -- if
 * the PTK is installed before EAPOL M4 has actually left the chip, M4 goes
 * out encrypted with a key the AP has not installed yet and the handshake
 * fails. This driver does not yet track pending EAPOL TX, so it CANNOT
 * reproduce that barrier; the risk is recorded here and in the .inx rather
 * than papered over, and it is the first thing to add if the handshake is
 * seen to fail at M4.
 *
 * The port is authorized only after every key in the request has been
 * accepted, which is the WiFiCx contract: association happens first with the
 * port closed, and this message is what opens it.
 */
static VOID
WdiHandleAddCipherKeys(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                       WIFIREQUEST Request, PVOID Buffer, UINT InputLength,
                       UINT OutputLength, UINT16 PortId, UINT32 TransactionId)
{
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS parsed;
    struct apple_bcm_wifi_iovar_op ops[APPLE_BCM_WIFI_KEY_MAX_OPS];
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;
    NTSTATUS status;
    size_t opCount = 0;
    UINT32 i;

    RtlZeroMemory(&parsed, sizeof(parsed));
    RtlZeroMemory(ops, sizeof(ops));
    WdiMakeTlvContext(Context, &tlv);

    if (InputLength < sizeof(WDI_MESSAGE_HEADER)) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_INPUT_TOO_SHORT, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    ndisStatus = ParseWdiSetAddCipherKeys(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED, STATUS_INVALID_PARAMETER);
        return;
    }

    for (i = 0; i < parsed.SetCipherKey.ElementCount; i++) {
        const WDI_SET_ADD_CIPHER_KEYS_CONTAINER *entry =
            &parsed.SetCipherKey.pElements[i];
        enum apple_bcm_wifi_key_kind kind;
        const uint8_t *keyData = NULL;
        size_t keyLength = 0;
        const uint8_t *rsc = NULL;
        size_t rscLength = 0;
        uint8_t peer[6];

        if (opCount >= APPLE_BCM_WIFI_KEY_MAX_OPS)
            break;

        /*
         * Only CCMP. The container can carry TKIP/WEP/GCMP/BIP blobs and this
         * driver refuses them for the same reason the connect path does: it
         * has no way to have tested any of them, and TKIP additionally needs
         * a MIC-key swap that is not implemented.
         */
        if (!entry->Optional.CCMPKey_IsPresent) {
            WDI_LOG(DPFLTR_WARNING_LEVEL,
                    "cipher key %lu carries no CCMP blob; only CCMP keys are "
                    "programmed by this driver\n", (ULONG)i);
            continue;
        }
        keyData = (const uint8_t *)entry->CCMPKey.pElements;
        keyLength = (size_t)entry->CCMPKey.ElementCount;

        /* WDI_CIPHER_KEY_TYPE_INFO_CONTAINER is a typedef of
         * WDI_CIPHER_KEY_TYPE_STRUCT (TlvGenerated_.hpp:4150), whose member
         * is KeyType (:1749). */
        kind = (entry->CipherKeyTypeInfo.KeyType ==
                WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY)
                   ? APPLE_BCM_WIFI_KEY_PAIRWISE
                   : APPLE_BCM_WIFI_KEY_GROUP;

        RtlZeroMemory(peer, sizeof(peer));
        if (entry->Optional.PeerMacAddress_IsPresent)
            RtlCopyMemory(peer, entry->PeerMacAddress.Address, sizeof(peer));
        else if (kind == APPLE_BCM_WIFI_KEY_PAIRWISE)
            /* A pairwise key with no peer address: fall back to the BSS we
             * associated to, which is what it can only mean. */
            RtlCopyMemory(peer, Context->Wdi.ConnectBssid, sizeof(peer));

        if (entry->Optional.ReceiveSequenceCount_IsPresent) {
            rsc = (const uint8_t *)entry->ReceiveSequenceCount
                      .ReceiveSequenceCount;
            rscLength = 6u;
        }

        if (!AppleBcmWifiBuildAddCipherKeyOp(
                entry->Optional.CipherKeyID_IsPresent
                    ? (uint32_t)entry->CipherKeyID.CipherKeyID
                    : 0u,
                keyData, keyLength, APPLE_BCM_WIFI_CRYPTO_ALGO_AES_CCM, kind,
                peer, rsc, rscLength, &ops[opCount])) {
            CleanupParsedWdiSetAddCipherKeys(&parsed);
            WDI_LOG(DPFLTR_ERROR_LEVEL,
                    "cipher key %lu (kind=%d, %Iu bytes) could not be encoded; "
                    "refusing rather than installing a key firmware would "
                    "accept and never use\n",
                    (ULONG)i, (int)kind, keyLength);
            WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                      OutputLength, PortId, TransactionId,
                      APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                      STATUS_INVALID_PARAMETER);
            return;
        }
        opCount++;
    }
    CleanupParsedWdiSetAddCipherKeys(&parsed);

    if (opCount == 0) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS,
                  STATUS_INVALID_PARAMETER);
        return;
    }

    status = WdiQueueWork(Context, WDI_SET_ADD_CIPHER_KEYS, NULL, ops,
                          opCount);
    if (!NT_SUCCESS(status)) {
        WdiRefuse(Context, Request, WDI_SET_ADD_CIPHER_KEYS, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }

    WDI_LOG(DPFLTR_INFO_LEVEL, "%Iu cipher key(s) queued for firmware\n",
            opCount);
    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

static VOID
WdiHandleDisconnect(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
                    PVOID Buffer, UINT OutputLength, UINT16 PortId,
                    UINT32 TransactionId)
{
    struct apple_bcm_wifi_iovar_op op;
    NTSTATUS status;

    RtlZeroMemory(&op, sizeof(op));
    AppleBcmWifiBuildDisconnectOp(&op);

    if (!WdiTaskClaim(Context, &Context->Wdi.ConnectTask, WDI_TASK_DISCONNECT,
                      PortId, TransactionId)) {
        WdiRefuse(Context, Request, WDI_TASK_DISCONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE, STATUS_DEVICE_BUSY);
        return;
    }

    status = WdiQueueWork(Context, WDI_TASK_DISCONNECT, NULL, &op, 1);
    if (!NT_SUCCESS(status)) {
        (VOID)WdiTaskRelease(Context, &Context->Wdi.ConnectTask, 0);
        WdiRefuse(Context, Request, WDI_TASK_DISCONNECT, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }

    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

/*
 * DOT11_RESET returns the port to a clean, disconnected state. The firmware
 * equivalent is a disassociation; there is no separate "reset" iovar, and
 * bringing the interface down would tear down the msgbuf rings this driver
 * depends on.
 */
static VOID
WdiHandleDot11Reset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, WIFIREQUEST Request,
                    PVOID Buffer, UINT OutputLength, UINT16 PortId,
                    UINT32 TransactionId)
{
    struct apple_bcm_wifi_iovar_op op;
    NTSTATUS status;

    RtlZeroMemory(&op, sizeof(op));
    AppleBcmWifiBuildDisconnectOp(&op);

    /*
     * Abandon any outstanding connect or disconnect first: after a reset
     * nothing may still be waiting for an M4 that will never come. Then take
     * the slot for the reset itself, so its own M4 goes out only once the
     * firmware has actually been told -- indicating completion before the work
     * item has run would be a lie about ordering, and the stack may start a
     * connect the instant it sees the reset complete.
     */
    (VOID)WdiTaskRelease(Context, &Context->Wdi.ConnectTask, 0);
    if (!WdiTaskClaim(Context, &Context->Wdi.ConnectTask, WDI_TASK_DOT11_RESET,
                      PortId, TransactionId)) {
        WdiRefuse(Context, Request, WDI_TASK_DOT11_RESET, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE, STATUS_DEVICE_BUSY);
        return;
    }

    status = WdiQueueWork(Context, WDI_TASK_DOT11_RESET, NULL, &op, 1);
    if (!NT_SUCCESS(status)) {
        (VOID)WdiTaskRelease(Context, &Context->Wdi.ConnectTask,
                             WDI_TASK_DOT11_RESET);
        WdiRefuse(Context, Request, WDI_TASK_DOT11_RESET, Buffer, OutputLength,
                  PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED, status);
        return;
    }

    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
}

/*
 * SET_RADIO_STATE carries the software radio state only; the hardware kill
 * switch is reported through capabilities. There is no firmware contact here,
 * so it completes inline.
 */
static VOID
WdiHandleSetRadioState(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                       WIFIREQUEST Request, PVOID Buffer, UINT InputLength,
                       UINT OutputLength, UINT16 PortId, UINT32 TransactionId)
{
    WDI_SET_RADIO_STATE_PARAMETERS parsed;
    TLV_CONTEXT tlv;
    NDIS_STATUS ndisStatus;

    RtlZeroMemory(&parsed, sizeof(parsed));
    WdiMakeTlvContext(Context, &tlv);

    ndisStatus = ParseWdiTaskSetRadioState(
        (ULONG)(InputLength - sizeof(WDI_MESSAGE_HEADER)),
        (UINT8 const *)Buffer + sizeof(WDI_MESSAGE_HEADER), &tlv, &parsed);
    if (ndisStatus != NDIS_STATUS_SUCCESS) {
        WdiRefuse(Context, Request, WDI_TASK_SET_RADIO_STATE, Buffer,
                  OutputLength, PortId, TransactionId,
                  APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED, STATUS_INVALID_PARAMETER);
        return;
    }

    WDI_LOG(DPFLTR_INFO_LEVEL, "software radio state set to %u\n",
            (UINT)parsed.SoftwareRadioState);
    CleanupParsedWdiTaskSetRadioState(&parsed);

    WdiCompleteHeaderOnly(Context, Request, Buffer, OutputLength, PortId,
                          TransactionId, NDIS_STATUS_SUCCESS);
    (VOID)WdiIndicateHeaderOnly(Context, WDI_INDICATION_RADIO_STATUS, PortId,
                                WDI_TRANSACTION_ID_UNSOLICIT,
                                NDIS_STATUS_SUCCESS);
}

/* ==========================================================================
 * Entry points
 * ========================================================================== */

/*
 * Publish the Wi-Fi capabilities.
 *
 * In WiFiCx these REPLACE the old WDI_GET_ADAPTER_CAPABILITIES (37) message:
 * the framework never sends it, and a driver that waits for it advertises
 * nothing at all. That is worth stating because the previous command surface
 * handled neither, so the adapter had no declared capabilities from either
 * route.
 *
 * Only the device and station sets are published here. Band and PHY
 * capabilities are deliberately NOT published: WIFI_BAND_INFO wants the valid
 * channel-mapping entries and channel widths per band, and WIFI_PHY_INFO wants
 * the supported data-rate table. This driver does not yet query the firmware's
 * regulatory or rate tables, and a fabricated channel list is worse than an
 * absent one -- it would invite the stack to ask for channels the firmware
 * will reject, turning a missing-capability problem into a scan that silently
 * returns nothing. Deriving them needs a live bring-up reading the "chanspecs"
 * and "cur_ratespec" iovars.
 */
static VOID
WdiPublishCapabilities(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    /* Static because WifiDeviceSetStationCapabilities stores the pointers
     * rather than copying the lists. */
    static DOT11_AUTH_CIPHER_PAIR unicastAlgorithms[] = {
        { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
        { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
    };
    static DOT11_AUTH_CIPHER_PAIR multicastAlgorithms[] = {
        { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
        { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
    };
    WIFI_DEVICE_CAPABILITIES deviceCapabilities;
    WIFI_STATION_CAPABILITIES stationCapabilities;
    NTSTATUS status;

    WIFI_DEVICE_CAPABILITIES_INIT(&deviceCapabilities);
    deviceCapabilities.HardwareRadioState = TRUE;
    deviceCapabilities.SoftwareRadioState = TRUE;
    /* [4388] Two spatial streams. Anything larger would be an invention; the
     * figure is not read back from firmware yet. */
    deviceCapabilities.NumRxStreams = 2;
    deviceCapabilities.NumTxStreams = 2;
    deviceCapabilities.NumRadios = 1;
    deviceCapabilities.SupportsNonWdiOidRequests = FALSE;
    deviceCapabilities.ActionFramesSupported = FALSE;
    deviceCapabilities.MACAddressRandomization = FALSE;
    deviceCapabilities.FastTransitionSupported = FALSE;
    /* Reported FALSE on purpose: SAE needs the WDI_SET_SAE_AUTH_PARAMS /
     * SAE_AUTH_PARAMS_NEEDED exchange, which this driver does not implement,
     * and claiming it would make the stack offer WPA3 networks it cannot
     * actually join. */
    deviceCapabilities.SAEAuthenticationSupported = FALSE;
    status = WifiDeviceSetDeviceCapabilities(Context->Device,
                                             &deviceCapabilities);
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "WifiDeviceSetDeviceCapabilities failed 0x%08lx\n", status);
    }

    WIFI_STATION_CAPABILITIES_INIT(&stationCapabilities);
    /* Must be >= the SSID count this driver is willing to put in one escan
     * request, or the stack may hand us more than we can carry. */
    stationCapabilities.ScanSSIDListSize = APPLE_BCM_WIFI_SCAN_MAX_SSIDS;
    stationCapabilities.DesiredSSIDListSize = 1;
    stationCapabilities.PrivacyExemptionListSize = 0;
    stationCapabilities.KeyMappingTableSize = 4;
    stationCapabilities.DefaultKeyTableSize = 4;
    stationCapabilities.WEPKeyValueMaxLength = 0;
    stationCapabilities.MFPCapable = 0;
    stationCapabilities.AutoPowerSaveMode = FALSE;
    /* FALSE: the host keeps the BSS list, because this driver forwards every
     * escan result straight through and caches nothing. */
    stationCapabilities.BSSListCachemanagement = FALSE;
    stationCapabilities.ConnectBSSSelectionOverride = FALSE;
    stationCapabilities.MaxNetworkOffloadListSize = 0;
    stationCapabilities.NumSupportedUnicastAlgorithms =
        RTL_NUMBER_OF(unicastAlgorithms);
    stationCapabilities.UnicastAlgorithmsList = unicastAlgorithms;
    stationCapabilities.NumSupportedMulticastDataAlgorithms =
        RTL_NUMBER_OF(multicastAlgorithms);
    stationCapabilities.MulticastDataAlgorithmsList = multicastAlgorithms;
    status = WifiDeviceSetStationCapabilities(Context->Device,
                                              &stationCapabilities);
    if (!NT_SUCCESS(status)) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "WifiDeviceSetStationCapabilities failed 0x%08lx\n", status);
    }

    WDI_LOG(DPFLTR_WARNING_LEVEL, "%s",
            "band and PHY capabilities are NOT published; if the stack "
            "declines to scan, that omission is the first thing to check\n");
}

NTSTATUS
AppleBcmWifiWdiInitialize(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &Context->Wdi;

    RtlZeroMemory(wdi, sizeof(*wdi));
    KeInitializeSpinLock(&Context->WdiLock);

    /*
     * The peer version drives every versioned container choice the TLV library
     * makes. It is read from the framework rather than assumed, because a
     * mismatch does not fail loudly -- it silently encodes the wrong container
     * shape, which is exactly the class of bug this whole file is built to
     * avoid.
     */
    wdi->PeerVersion = (uint32_t)WifiDeviceGetOsWdiVersion(Context->Device);
    wdi->Initialized = 1;

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "WDI surface ready: peer version %lu.%lu.%lu (driver built against "
            "WDI_VERSION_LATEST %u.%u.%u, wlan/2.0 TLV library)\n",
            (ULONG)((wdi->PeerVersion >> 16) & 0xffu),
            (ULONG)((wdi->PeerVersion >> 8) & 0xffu),
            (ULONG)(wdi->PeerVersion & 0xffu),
            (UINT)((WDI_VERSION_LATEST >> 16) & 0xffu),
            (UINT)((WDI_VERSION_LATEST >> 8) & 0xffu),
            (UINT)(WDI_VERSION_LATEST & 0xffu));

    if (wdi->PeerVersion < WDI_VERSION_MIN_SUPPORTED) {
        WDI_LOG(DPFLTR_ERROR_LEVEL,
                "peer WDI version 0x%08lx is below WDI_VERSION_MIN_SUPPORTED "
                "0x%08lx; the TLV library will reject every message\n",
                (ULONG)wdi->PeerVersion, (ULONG)WDI_VERSION_MIN_SUPPORTED);
        return STATUS_REVISION_MISMATCH;
    }

    WdiPublishCapabilities(Context);
    return STATUS_SUCCESS;
}

VOID
AppleBcmWifiWdiDispatch(WDFDEVICE Device, WIFIREQUEST Request)
{
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT context = AppleBcmWifiGetContext(Device);
    PAPPLE_BCM_WIFI_WDI_STATE wdi = &context->Wdi;
    UINT16 messageId = WifiRequestGetMessageId(Request);
    UINT inputLength = 0;
    UINT outputLength = 0;
    PVOID buffer;
    const WDI_MESSAGE_HEADER *header;
    UINT16 portId;
    UINT32 transactionId;
    const char *name;

    buffer = WifiRequestGetInOutBuffer(Request, &inputLength, &outputLength);
    name = AppleBcmWifiWdiMessageName(messageId);
    wdi->CommandsSeen++;

    WDI_LOG(DPFLTR_INFO_LEVEL,
            "command %s (id=%u) in=%u out=%u firmware-ready=%d\n",
            name != NULL ? name : "unrecognized", messageId, inputLength,
            outputLength, context->FirmwareReady);

    /*
     * Every WDI command buffer begins with a 16-byte WDI_MESSAGE_HEADER; the
     * TLV blob follows it. Without at least that much there is nothing to
     * reply into and no transaction id to quote back.
     */
    if (buffer == NULL || inputLength < sizeof(WDI_MESSAGE_HEADER)) {
        WdiRecordRefusal(context, messageId,
                         APPLE_BCM_WIFI_WDI_INPUT_TOO_SHORT);
        WifiRequestSetBytesNeeded(Request, (UINT)sizeof(WDI_MESSAGE_HEADER));
        WifiRequestComplete(Request, STATUS_BUFFER_OVERFLOW, 0);
        return;
    }

    header = (const WDI_MESSAGE_HEADER *)buffer;
    portId = header->PortId;
    transactionId = header->TransactionId;

    if (!wdi->Initialized) {
        WdiRefuse(context, Request, messageId, buffer, outputLength, portId,
                  transactionId, APPLE_BCM_WIFI_WDI_FIRMWARE_NOT_READY,
                  STATUS_DEVICE_NOT_READY);
        return;
    }

    /*
     * Commands that reach the chip need firmware. Ones that do not (radio
     * state, adapter configuration) are answered regardless, because refusing
     * them can stall initialization before firmware ever gets a chance to run.
     */
    switch (messageId) {
    case WDI_TASK_SCAN:
    case WDI_TASK_CONNECT:
    case WDI_TASK_DISCONNECT:
    case WDI_TASK_DOT11_RESET:
        if (!context->FirmwareReady) {
            WdiRefuse(context, Request, messageId, buffer, outputLength, portId,
                      transactionId, APPLE_BCM_WIFI_WDI_FIRMWARE_NOT_READY,
                      STATUS_DEVICE_NOT_READY);
            return;
        }
        break;
    default:
        break;
    }

    switch (messageId) {
    case WDI_TASK_SCAN:
        WdiHandleScan(context, Request, buffer, inputLength, outputLength,
                      portId, transactionId);
        return;

    case WDI_TASK_CONNECT:
        WdiHandleConnect(context, Request, buffer, inputLength, outputLength,
                         portId, transactionId);
        return;

    case WDI_SET_ADD_CIPHER_KEYS:
        WdiHandleAddCipherKeys(context, Request, buffer, inputLength,
                               outputLength, portId, transactionId);
        return;

    case WDI_TASK_DISCONNECT:
        WdiHandleDisconnect(context, Request, buffer, outputLength, portId,
                            transactionId);
        return;

    case WDI_TASK_DOT11_RESET:
        WdiHandleDot11Reset(context, Request, buffer, outputLength, portId,
                            transactionId);
        return;

    case WDI_TASK_SET_RADIO_STATE:
        WdiHandleSetRadioState(context, Request, buffer, inputLength,
                               outputLength, portId, transactionId);
        return;

    case WDI_SET_ADAPTER_CONFIGURATION:
        /*
         * Adapter-scope property, sent before any port exists. Its payload is
         * advisory for this device (link-quality bar map, PLDR support,
         * optional configured MAC). Accepting it with a success header is what
         * lets initialization proceed; there is nothing to program.
         */
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId, NDIS_STATUS_SUCCESS);
        return;

    case WDI_TASK_OPEN:
        /*
         * WiFiCx does not send this -- firmware loading is driven by the WDF
         * power/PnP callbacks instead. Kept only so that a stack which does
         * send it gets a coherent answer rather than a refusal.
         */
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId,
                              context->FirmwareReady ? NDIS_STATUS_SUCCESS
                                                     : NDIS_STATUS_FAILURE);
        return;

    case WDI_TASK_CLOSE:
        WdiCompleteHeaderOnly(context, Request, buffer, outputLength, portId,
                              transactionId, NDIS_STATUS_SUCCESS);
        return;

    default:
        /*
         * Unimplemented, and said so by name. Everything the stack asks for
         * that lands here is a concrete, attributable gap -- which is the
         * whole point, because a blanket STATUS_NOT_SUPPORTED is what hid the
         * absence of this command surface in the first place.
         */
        WdiRefuse(context, Request, messageId, buffer, outputLength, portId,
                  transactionId, APPLE_BCM_WIFI_WDI_UNIMPLEMENTED_MESSAGE,
                  STATUS_NOT_SUPPORTED);
        return;
    }
}
