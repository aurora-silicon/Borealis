/* SPDX-License-Identifier: MIT */
#pragma once
/* Include windows.h/winioctl.h in user mode, ntddk.h in kernel mode first.
 * All controls are METHOD_BUFFERED and restricted to administrators by the
 * device ACL. No pointer or CPU/DMA address crosses this interface. */
#define CEN_WIFI_ABI 1u
#define IOCTL_CEN_WIFI_STATUS CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa10, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_CEN_WIFI_SCAN CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa11, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_CEN_WIFI_CONNECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa12, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_CEN_WIFI_DISCONNECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0xa13, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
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
} CEN_WIFI_STATUS;
