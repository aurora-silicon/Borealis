/* SPDX-License-Identifier: MIT */
#pragma once
/* Include windows.h/winioctl.h in user mode, ntddk.h in kernel mode first.
 * All controls are METHOD_BUFFERED and restricted to administrators by the
 * device ACL. No pointer or CPU/DMA address crosses this interface. */
#define CEN_WIFI_ABI 2u
#define IOCTL_CEN_WIFI_STATUS CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa10, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_CEN_WIFI_SCAN CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa11, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_CEN_WIFI_CONNECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa12, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_CEN_WIFI_DISCONNECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa13, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_CEN_WIFI_SET_COUNTRY CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa14, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define CEN_BSS_LIMIT 64u

typedef struct _CEN_WIFI_BSS {
    UCHAR Bssid[6];
    UCHAR Channel, Band; /* ACI 0=2.4 GHz, 1=5 GHz. 6 GHz is not qualified. */
    CHAR Rssi;
    UCHAR SsidLength;
    UCHAR Ssid[32];
    USHORT RsnCapabilities;
    UCHAR Wpa2Ccmp;
    UCHAR Reserved;
} CEN_WIFI_BSS;
typedef struct _CEN_WIFI_SCAN_RESULT {
    ULONG Version, Count;
    CEN_WIFI_BSS Entries[CEN_BSS_LIMIT];
} CEN_WIFI_SCAN_RESULT;
typedef struct _CEN_WIFI_CONNECT {
    ULONG Version;
    UCHAR Bssid[6], SsidLength, PassphraseLength;
    UCHAR Ssid[32], Passphrase[64], Pmk[32];
} CEN_WIFI_CONNECT;
typedef struct _CEN_WIFI_STATUS {
    ULONG Version, Ready, Connected, Faulted;
    LONG LastStatus;
    ULONG TxSubmitted, TxCompleted, TxFailed, RxDelivered, RxDropped;
    UCHAR Country[2], CountryConfigured, Reserved;
} CEN_WIFI_STATUS;

/* Bounded startup evidence; never contains command payloads or credentials.
 * InitPhase: 1=IPC, 11..14=control pair, 20=commands, 30=data rings, 40=ready. */
#define IOCTL_CEN_WIFI_DIAGNOSTIC CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa15, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_WIFI_DIAGNOSTIC {
    ULONG Version, InitPhase, LastCommand, MainHead, MainTag;
    ULONG CommandHead, Sequence, ReplyCommand, ReplyStatus, ReplySequence, DataReady;
} CEN_WIFI_DIAGNOSTIC;

/* Explicit opt-in DRAM logger metadata. No firmware payload is returned. */
#define IOCTL_CEN_WIFI_LOG_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa16, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_WIFI_LOG_INFO {
    ULONG Version, Requested, Attempted, Ready;
    LONG Status;
    ULONG Bytes;
    ULONGLONG Ipa;
} CEN_WIFI_LOG_INFO;

/* Payload-free, serialized transport progress; counters include drain calls
 * only, excluding initial credit posting and explicit command submission. */
#define IOCTL_CEN_WIFI_PROGRESS CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa17, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_WIFI_PROGRESS {
    ULONG Version, PollCalls, ControlReposted, DataRxReposted;
    ULONG ControlDoorbells, DataRxDoorbells, DataTxDoorbells, FirstFaultPoll;
    ULONGLONG FirstFaultAgeMs;
} CEN_WIFI_PROGRESS;

#define IOCTL_CEN_WIFI_FILTER_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa18, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_WIFI_FILTER_INFO {
    ULONG Version, PacketFilter, Changes, MulticastCount;
} CEN_WIFI_FILTER_INFO;

/* Read-only link lifecycle evidence. No peer, packet, key or DMA address. */
#define IOCTL_CEN_WIFI_SESSION_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa19, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_WIFI_SESSION_INFO {
    ULONG Version, Generation, UsedSession, DisconnectPending;
    ULONG DisconnectEvents, DisconnectCount, OutstandingTx, ReplyWireCommand;
    LONG LastDisconnectStatus;
} CEN_WIFI_SESSION_INFO;
