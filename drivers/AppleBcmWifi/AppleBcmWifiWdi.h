/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_WDI_H
#define APPLE_BCM_WIFI_WDI_H

/*
 * WDI command surface for the WiFiCx transport.
 *
 * WHAT THE ENCODING IS, AND WHY IT IS NOT GUESSED AT
 * -------------------------------------------------
 * The WDI parameter blobs are Microsoft's WABI TLV encoding. This driver does
 * NOT reimplement that encoding. The pinned WDK ships the generator/parser as
 * a real ARM64 kernel-mode static library:
 *
 *     Lib/10.0.26100.0/km/ARM64/wlan/2.0/WificxTLVGenParse.lib
 *
 * built from onecoreuap/net/wlan/sys/wificx/wificxtlvgenparseddk. It defines
 * WDI_TLV::GENERATOR::GenerateMessage and WDI_TLV::PARSER::ParseMessage plus
 * every per-message Generate, Parse and CleanupParsed wrapper declared in
 * <wlan/2.0/TlvGenerated_.hpp>. We link it and call the "flat C" entry points
 * directly, so the wire encoding is correct by construction rather than by
 * transcription. See AppleBcmWifiWdiAlloc.cpp for the two allocator operators
 * the library requires from its host.
 *
 * WHICH TLV VERSION PAIRS WITH THIS DRIVER
 * ----------------------------------------
 * km/wlan/1.0/WABIModel.xml says its message ids track dot11wdi.h, whose
 * WDI_VERSION_LATEST is WDI_VERSION_1_1_12 -- the legacy NDIS WDI
 * miniport model. km/wlan/2.0/WiFiCxModel.xml says its message ids track
 * dot11wificxintf.h, whose WDI_VERSION_LATEST is WDI_VERSION_2_0_13 -- that is
 * WiFiCx. This driver binds WifiCx 1.2 (AppleBcmWifi.vcxproj WifiCxVersion,
 * tools/driver build bcm-wifi) and includes <wificx.h>, which
 * includes dot11wificxintf.h. Therefore wlan/2.0 is the correct pairing, and
 * WificxTLVGenParse.lib is the correct library. Mixing in dot11wdi.h would
 * silently redefine WDI_VERSION_LATEST to the 1.x value.
 *
 * MESSAGE FRAMING
 * ---------------
 * The buffer WifiRequestGetInOutBuffer returns begins with a 16-byte
 * WDI_MESSAGE_HEADER and is followed by the TLV blob. The message id is NOT in
 * the buffer -- it comes from WifiRequestGetMessageId. On completion,
 * WifiRequestComplete's BytesWritten INCLUDES the header. That is why every
 * Generate* call here passes ReservedHeaderLength = sizeof(WDI_MESSAGE_HEADER):
 * the library returns a buffer whose first ReservedHeaderLength bytes are
 * zero-filled and reserved for us, with the TLVs starting immediately after
 * them, and the returned length covers both. We stamp the header into that gap.
 *
 * TASK LIFECYCLE
 * --------------
 * A task command's WifiRequestComplete (the "M3") means "task STARTED", not
 * "task done". The real result is delivered later as a task-completion
 * indication (the "M4") carrying the SAME TransactionId as the M1. An M4 must
 * only be sent if the M3 reported success in BOTH the NTSTATUS and the
 * WDI_MESSAGE_HEADER.Status. Unsolicited indications instead carry
 * TransactionId == WDI_TRANSACTION_ID_UNSOLICIT (0).
 */

#include <stddef.h>
#include <stdint.h>

#include "AppleBcmWifiCore.h"
#include "AppleBcmWifiScanCore.h"

/*
 * Kept acyclic exactly like AppleBcmWifiHardware.h: this header is included by
 * AppleBcmWifi.h so the state block can be embedded in the device context, so
 * it may only ever refer to the context by its struct tag.
 */
struct _APPLE_BCM_WIFI_DEVICE_CONTEXT;

/*
 * Capacity handed to AppleBcmWifiBuildConnectSequenceEx. 0.73 grew the
 * longest sequence to 8 ops (wpaie joined the WPA2 path; an SAE sequence
 * with an RSNE reaches 9: wpaie, infra, auth, wsec, mfp, wpa_auth, sup_wpa,
 * wpaie-clear, password, join = 10) -- the old comment here claiming "7 ops,
 * so 8 is both the floor and the ceiling" was stale the day the Ex builder
 * landed (audit W4 item 4). Sized to the Core layer's own worst-case bound
 * so the two can never drift apart again.
 */
#define APPLE_BCM_WIFI_CONNECT_MAX_OPS APPLE_BCM_WIFI_CONNECT_SEQUENCE_MAX_OPS
/* WDI_SET_ADD_CIPHER_KEYS can carry several keys in one message. Four covers
 * the PTK plus a GTK plus an IGTK with room to spare; anything beyond that is
 * dropped rather than overrunning, and logged. */
#define APPLE_BCM_WIFI_KEY_MAX_OPS 4u

/*
 * Why a task slot exists at all: WiFiCx may have exactly one scan and one
 * connect-family task outstanding, and the M4 has to quote the M1's
 * TransactionId and PortId back. Those three fields ARE the task.
 */
typedef struct _APPLE_BCM_WIFI_WDI_TASK {
    uint16_t MessageId;     /* WDI_TASK_* that opened the slot; 0 = idle */
    uint16_t PortId;        /* PortId from the M1 header */
    uint32_t TransactionId; /* TransactionId from the M1 header */
} APPLE_BCM_WIFI_WDI_TASK, *PAPPLE_BCM_WIFI_WDI_TASK;

/*
 * Every refusal this layer can emit. The whole point of this enum is that a
 * refused WDI command is attributable after the fact from a single log line or
 * from the telemetry record -- the previous surface returned a bare
 * STATUS_NOT_SUPPORTED for everything, which is what hid the missing command
 * surface in the first place. APPEND ONLY; never renumber.
 */
enum apple_bcm_wifi_wdi_refusal {
    APPLE_BCM_WIFI_WDI_OK = 0,
    /* The message id is one we have deliberately not implemented. */
    APPLE_BCM_WIFI_WDI_UNIMPLEMENTED_MESSAGE = 1,
    /* Firmware has not reached the point where it can accept commands. */
    APPLE_BCM_WIFI_WDI_FIRMWARE_NOT_READY = 2,
    /* WifiRequestGetInOutBuffer gave us less than a WDI_MESSAGE_HEADER. */
    APPLE_BCM_WIFI_WDI_INPUT_TOO_SHORT = 3,
    /* Microsoft's TLV parser rejected the parameter blob. */
    APPLE_BCM_WIFI_WDI_TLV_PARSE_FAILED = 4,
    /* Microsoft's TLV generator failed to build a response/indication. */
    APPLE_BCM_WIFI_WDI_TLV_GENERATE_FAILED = 5,
    /* The caller's output buffer is too small; bytes-needed was reported. */
    APPLE_BCM_WIFI_WDI_OUTPUT_TOO_SHORT = 6,
    /* A task of this family is already outstanding. */
    APPLE_BCM_WIFI_WDI_TASK_ALREADY_ACTIVE = 7,
    /* The firmware IOCTL that would carry out the task failed. */
    APPLE_BCM_WIFI_WDI_FIRMWARE_COMMAND_FAILED = 8,
    /* Parameters parsed cleanly but describe something we cannot do. */
    APPLE_BCM_WIFI_WDI_UNSUPPORTED_PARAMETERS = 9,
    /* WDFMEMORY for an indication could not be allocated. */
    APPLE_BCM_WIFI_WDI_INDICATION_ALLOC_FAILED = 10,
    /* Called at an IRQL where the firmware channel cannot be used. */
    APPLE_BCM_WIFI_WDI_WRONG_IRQL = 11,
    /* Connect asked for a security mode whose key material WDI has not
     * delivered to us -- see the WPA note in AppleBcmWifiWdi.c. */
    APPLE_BCM_WIFI_WDI_SECURITY_NOT_SUPPORTED = 12,
};

/*
 * WDI-side state. Embedded in the device context.
 *
 * ScanLock guards ScanTask + ScanReportCount. It is a DISPATCH_LEVEL spin lock
 * because escan results arrive in the completion DPC while WDI commands arrive
 * at <= DISPATCH_LEVEL from the framework.
 */
typedef struct _APPLE_BCM_WIFI_WDI_STATE {
    /* Peer WDI version, from WifiDeviceGetOsWdiVersion. Handed to every
     * Generate/Parse call as TLV_CONTEXT::PeerVersion, which is how the
     * library picks version-gated containers. Zero until Initialize runs. */
    uint32_t PeerVersion;
    uint8_t Initialized;

    APPLE_BCM_WIFI_WDI_TASK ScanTask;
    APPLE_BCM_WIFI_WDI_TASK ConnectTask;

    /* Monotonic escan sync id. Firmware echoes it in every escan result, so a
     * result from an aborted scan can be told apart from a live one. */
    uint32_t ScanSyncId;
    uint32_t ScanReportCount;

    /* Last refusal, for the log line and for post-mortem. */
    uint32_t LastRefusal;
    uint16_t LastRefusedMessageId;

    /* Counters -- cheap, and they answer "did the stack ever ask?" without a
     * live debugger, which has repeatedly been the question that mattered. */
    uint32_t CommandsSeen;
    uint32_t CommandsRefused;
    uint32_t IndicationsSent;
    uint32_t BssEntriesReported;

    /* Cached connect target, so the firmware LINK/SET_SSID event can be
     * turned into the association result WDI expects. */
    uint8_t ConnectBssid[6];
    uint8_t ConnectSsid[32];
    uint8_t ConnectSsidLength;
    uint8_t ConnectSecurity; /* enum apple_bcm_wifi_security */
    /* The "mfp" value the connect sequence programmed
     * (APPLE_BCM_WIFI_MFP_*), recorded so the association result can
     * report the ACTUAL management-frame-protection negotiation
     * (MulticastMgmtCipherAlgorithm = BIP when nonzero) instead of
     * hard-coding NONE while firmware protects the association. */
    uint8_t ConnectMfp;
} APPLE_BCM_WIFI_WDI_STATE, *PAPPLE_BCM_WIFI_WDI_STATE;

/*
 * Entry points. Declared only when the Windows headers are in scope, so the
 * portable half of the driver (and the host test build) can include this
 * header for the state and enum definitions alone.
 */
#ifdef _KERNEL_MODE

/* Capture the peer WDI version and reset the state block. Must run after
 * WifiDeviceInitialize, because WifiDeviceGetOsWdiVersion needs the class
 * extension to be attached. */
NTSTATUS AppleBcmWifiWdiInitialize(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/*
 * Publish the MEASURED band and PHY capabilities (0.74.0.0): queries the
 * firmware via AppleBcmWifiHwQueryRadioCapabilities() and hands WiFiCx only
 * what came back -- WifiDeviceSetBandCapabilities gets the decoded chanspec
 * channel list per band, WifiDeviceSetPhyCapabilities the PHY generations
 * the nmode/vhtmode/he probes confirmed. Zero decoded chanspecs publishes
 * NOTHING (fail-closed). Call once per start, at PASSIVE_LEVEL, on a proven
 * transport, BEFORE FirmwareReady is set -- WlanSvc needs these before it
 * will surface a Wi-Fi interface, so they must exist before the adapter
 * does. All outcomes land in the v50 telemetry receipts.
 */
VOID AppleBcmWifiWdiPublishRadioCapabilities(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);

/* The whole of EvtWifiDeviceSendCommand. */
VOID AppleBcmWifiWdiDispatch(WDFDEVICE Device, WIFIREQUEST Request);

/*
 * Firmware event hooks. All three are safe at DISPATCH_LEVEL, which is where
 * the completion DPC calls them from.
 *
 * Payload/Length for the scan-result hook are the escan event payload -- the
 * bytes AFTER the 72-byte Broadcom event framing -- and are only valid for the
 * duration of the call, because the event buffer is reposted to firmware
 * immediately afterwards.
 */
VOID AppleBcmWifiWdiIndicateScanResult(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, const uint8_t *Payload,
    size_t Length);
VOID AppleBcmWifiWdiCompleteScan(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, BOOLEAN Success);
VOID AppleBcmWifiWdiCompleteConnect(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, BOOLEAN Success);
VOID AppleBcmWifiWdiCompleteDisconnect(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context);
VOID AppleBcmWifiWdiCompleteDot11Reset(
    struct _APPLE_BCM_WIFI_DEVICE_CONTEXT *Context, BOOLEAN Success);

#endif /* _KERNEL_MODE */

/* Human-readable name for a refusal, for logs and telemetry decoding. */
const char *AppleBcmWifiWdiRefusalName(uint32_t Refusal);

/* Human-readable name for a WDI message id we know about. Returns NULL for
 * ids outside the set this driver recognizes, which is itself the answer to
 * "what did the stack just ask for that we do not handle?". */
const char *AppleBcmWifiWdiMessageName(uint16_t MessageId);

#endif /* APPLE_BCM_WIFI_WDI_H */
