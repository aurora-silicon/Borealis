/* SPDX-License-Identifier: MIT */
#pragma once
#include "../AppleCentauriCommon/Centauri.h"
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include "CentauriWifiIoctl.h"
#include "CentauriWifiScan.h"

typedef struct _WIFI_DEVICE {
    CEN_DEVICE Bus;
    NETADAPTER Adapter;
    NETPACKETQUEUE TxQueue, RxQueue;
    NET_EXTENSION TxVa, RxVa;
    KSPIN_LOCK QueueLock;
    WDFTIMER Timer;
    WDFQUEUE ControlQueue;
    CEN_FIFO Tx, Rx;
    CEN_PACKET Scratch;
    CEN_WIFI_SCAN_RESULT Scan;
    CEN_SCAN_STATE ScanState;
    USHORT AssociationStatus;
    ULONG AssociationEvents;
    ULONGLONG AssociationTime;
    UCHAR Address[6];
    UCHAR Country[3];
    USHORT RxNext[5], RxPost[5], CommandHead, Sequence;
    USHORT ReplySequence, ReplyStatus, ConnectStatus;
    ULONG ReplyCommand, ChannelsSeen, ScansDone;
    ULONG TxSubmitted, TxCompleted, TxFailed, RxDelivered, RxDropped;
    USHORT TxLength[128];
    BOOLEAN TxBusy[128];
    BOOLEAN Ready, Connected, ConnectDone, DisconnectDone, DataReady;
    BOOLEAN ReplyValid, AdapterStarted, NormalTxOpened, UsedSession;
    volatile LONG Stopping, TxNotify, RxNotify, TxActive, RxActive;
} WIFI_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WIFI_DEVICE, WifiGet)

NTSTATUS WifiRadioStart(WIFI_DEVICE *W);
NTSTATUS WifiPoll(WIFI_DEVICE *W);
NTSTATUS WifiScan(WIFI_DEVICE *W, WDFREQUEST Request);
NTSTATUS WifiConnect(WIFI_DEVICE *W, const CEN_WIFI_CONNECT *Request);
NTSTATUS WifiDisconnect(WIFI_DEVICE *W);
VOID WifiLink(WIFI_DEVICE *W, BOOLEAN Connected);
