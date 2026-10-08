/* SPDX-License-Identifier: MIT */
#include "CentauriWifi.h"

/* Initial Windows surface: NetAdapterCx Ethernet framing over the N1 WLAN
 * datapath, with explicit scan/connect IOCTLs. This is not a WifiCx client
 * and intentionally does not advertise Windows WLAN Settings support. */
typedef struct _WIFI_QUEUE {
    WIFI_DEVICE *Device;
    BOOLEAN Receive, Cancelled;
    CEN_PACKET Packet;
} WIFI_QUEUE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WIFI_QUEUE, WifiQueueGet)
typedef struct _WIFI_ADAPTER { WIFI_DEVICE *Device; } WIFI_ADAPTER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WIFI_ADAPTER, WifiAdapterGet)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD WifiAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE WifiPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE WifiRelease;
EVT_WDF_DEVICE_D0_ENTRY WifiEnter;
EVT_WDF_DEVICE_D0_EXIT WifiExit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL WifiIoctl;
static BOOLEAN WifiService(PVOID Context,ULONG Messages);
/* Startup-only diagnostic survives a failed AddDevice and image unload.
 * No packet data, identity, credential or address is written to this value. */
static NTSTATUS WifiStartupStatus(WDFDRIVER Driver,ULONG Phase,NTSTATUS Status)
{
    DECLARE_CONST_UNICODE_STRING(name,L"StartupStatus");
    ULONG record[2]={Phase,(ULONG)Status};WDFKEY key;
    if(NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver,KEY_SET_VALUE,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        (VOID)WdfRegistryAssignValue(key,&name,REG_BINARY,sizeof(record),record);
        WdfRegistryClose(key);
    }
    return Status;
}

EVT_NET_ADAPTER_CREATE_TXQUEUE WifiCreateTx;
EVT_NET_ADAPTER_CREATE_RXQUEUE WifiCreateRx;
EVT_PACKET_QUEUE_ADVANCE WifiAdvanceTx;
EVT_PACKET_QUEUE_ADVANCE WifiAdvanceRx;
EVT_PACKET_QUEUE_CANCEL WifiCancel;
EVT_PACKET_QUEUE_START WifiQueueStart;
EVT_PACKET_QUEUE_STOP WifiQueueStop;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED WifiNotify;
EVT_NET_ADAPTER_SET_RECEIVE_FILTER WifiSetReceiveFilter;

VOID WifiSetReceiveFilter(NETADAPTER Adapter, NETRECEIVEFILTER Filter) {
    WIFI_DEVICE *w = WifiAdapterGet(Adapter)->Device;
    /* Same station frontend contract as the working M2 driver. The N1
     * transport supplies Ethernet MSDUs; record the OS receive policy
     * without issuing firmware commands from the NetAdapterCx callback. */
    InterlockedExchange(&w->PacketFilter, (LONG)NetReceiveFilterGetPacketFilter(Filter));
    InterlockedExchange(&w->MulticastCount, (LONG)NetReceiveFilterGetMulticastAddressCount(Filter));
    InterlockedIncrement(&w->FilterChanges);
}

VOID WifiLink(WIFI_DEVICE *W, BOOLEAN Connected) {
    NET_ADAPTER_LINK_STATE state; KIRQL irql;
    /* Use the existing TX FIFO lock to order link changes against enqueue.
     * A packet gathered across a disconnect/reconnect belongs to the old
     * connection even if the new connection is already up when copy ends. */
    KeAcquireSpinLock(&W->Tx.Lock, &irql);
    if (W->Connected != Connected) {
        InterlockedIncrement(&W->LinkGeneration);
        W->Connected = Connected;
    }
    KeReleaseSpinLock(&W->Tx.Lock, irql);
    if (!Connected) { CenFifoClear(&W->Tx); CenFifoClear(&W->Rx); }
    if (!W->Adapter) return;
    if (Connected)
        NET_ADAPTER_LINK_STATE_INIT(&state, NDIS_LINK_SPEED_UNKNOWN,
            MediaConnectStateConnected, MediaDuplexStateFull,
            NetAdapterPauseFunctionTypeUnsupported, NetAdapterAutoNegotiationFlagNone);
    else NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&state);
    NetAdapterSetLinkState(W->Adapter, &state);
}

static VOID WifiWakeQueue(WIFI_DEVICE *W, BOOLEAN Receive) {
    KIRQL irql; NETPACKETQUEUE queue; BOOLEAN actionable;
    CEN_FIFO *fifo = Receive ? &W->Rx : &W->Tx;
    volatile LONG *enabled = Receive ? &W->RxNotify : &W->TxNotify;
    /* A notification promises actual work. In particular, an empty RX
     * notification makes NetAdapterCx re-arm, which must not schedule an
     * endless service/notification cycle. TX packets are returned at copy
     * time; only a previously full software FIFO needs a later wake. */
    if (!Receive && !InterlockedCompareExchange(&W->TxBlocked,0,0)) return;
    KeAcquireSpinLock(&fifo->Lock,&irql);
    actionable = Receive ? fifo->Read != fifo->Write :
        (fifo->Write + 1) % CEN_FIFO_COUNT != fifo->Read;
    KeReleaseSpinLock(&fifo->Lock,irql);
    if (!actionable) return;
    KeAcquireSpinLock(&W->QueueLock, &irql);
    queue = Receive ? W->RxQueue : W->TxQueue;
    if (queue && InterlockedCompareExchange(enabled, 0, 1) == 1) WdfObjectReference(queue);
    else queue = NULL;
    KeReleaseSpinLock(&W->QueueLock, irql);
    if (queue) {
        if (Receive) NetRxQueueNotifyMoreReceivedPacketsAvailable(queue);
        else NetTxQueueNotifyMoreCompletedPacketsAvailable(queue);
        WdfObjectDereference(queue);
    }
}
static BOOLEAN WifiService(PVOID Context,ULONG Messages)
{
    WIFI_DEVICE *w=Context;BOOLEAN healthy;
    UNREFERENCED_PARAMETER(Messages);
    if(InterlockedCompareExchange(&w->Stopping,0,0))return FALSE;
    WdfWaitLockAcquire(w->Bus.Lock,NULL);
    if(w->Bus.Running && !NT_SUCCESS(WifiPoll(w))) {w->Ready=FALSE;WifiLink(w,FALSE);}
    healthy=!w->Bus.Faulted;
    WdfWaitLockRelease(w->Bus.Lock);
    WifiWakeQueue(w,FALSE);WifiWakeQueue(w,TRUE);return healthy;
}

VOID WifiQueueStart(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device; KIRQL irql;
    q->Cancelled = FALSE;
    KeAcquireSpinLock(&w->QueueLock, &irql);
    if (q->Receive) { w->RxQueue = Queue; InterlockedExchange(&w->RxActive, 1); }
    else { w->TxQueue = Queue; InterlockedExchange(&w->TxBlocked,0); InterlockedExchange(&w->TxActive, 1); }
    KeReleaseSpinLock(&w->QueueLock, irql);
}
VOID WifiQueueStop(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device; KIRQL irql;
    KeAcquireSpinLock(&w->QueueLock, &irql);
    if (q->Receive) { w->RxQueue = NULL; InterlockedExchange(&w->RxActive, 0); InterlockedExchange(&w->RxNotify, 0); }
    else { w->TxQueue = NULL; InterlockedExchange(&w->TxActive, 0); InterlockedExchange(&w->TxNotify, 0); }
    KeReleaseSpinLock(&w->QueueLock, irql);
}
VOID WifiNotify(NETPACKETQUEUE Queue, BOOLEAN Enabled) {
    WIFI_QUEUE *q = WifiQueueGet(Queue);
    InterlockedExchange(q->Receive ? &q->Device->RxNotify : &q->Device->TxNotify, Enabled);
    /* Arm before checking producer state to cover an arrival racing with
     * re-enable. The passive producer also checks the armed flag. */
    if(Enabled)WifiWakeQueue(q->Device,q->Receive);
}
VOID WifiCancel(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue);
    const NET_RING_COLLECTION *rings = q->Receive ? NetRxQueueGetRingCollection(Queue) : NetTxQueueGetRingCollection(Queue);
    NET_RING *packets = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragments = NetRingCollectionGetFragmentRing(rings);
    ULONG i;
    q->Cancelled = TRUE;
    for (i = packets->BeginIndex; i != packets->EndIndex; i = NetRingIncrementIndex(packets, i))
        NetRingGetPacketAtIndex(packets, i)->Ignore = 1;
    packets->BeginIndex = packets->NextIndex = packets->EndIndex;
    fragments->BeginIndex = fragments->NextIndex = fragments->EndIndex;
}
VOID WifiAdvanceTx(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device;
    const NET_RING_COLLECTION *rings = NetTxQueueGetRingCollection(Queue);
    NET_RING *packets = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragments = NetRingCollectionGetFragmentRing(rings);
    ULONG index = packets->BeginIndex, fragmentEnd = fragments->BeginIndex;
    BOOLEAN submitted = FALSE;
    LONG generation = InterlockedCompareExchange(&w->LinkGeneration, 0, 0);
    if (q->Cancelled) { WifiCancel(Queue); return; }
    InterlockedExchange(&w->TxBlocked,0);
    while (index != packets->EndIndex) {
        NET_PACKET *packet = NetRingGetPacketAtIndex(packets, index);
        ULONG fi = packet->FragmentIndex, count = packet->FragmentCount, length = 0;
        BOOLEAN valid = !packet->Ignore && count > 0;
        while (count--) {
            NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fragments, fi);
            NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&w->TxVa, fi);
            if (!va || !va->VirtualAddress || f->Offset > f->Capacity ||
                f->ValidLength > f->Capacity - f->Offset || f->ValidLength > 2048u - length) valid = FALSE;
            if (valid) {
                RtlCopyMemory(q->Packet.Bytes + length, (PUCHAR)va->VirtualAddress + f->Offset, (SIZE_T)f->ValidLength);
                length += (ULONG)f->ValidLength;
            }
            fi = NetRingIncrementIndex(fragments, fi);
        }
        if (valid && length >= 14) {
            KIRQL irql; ULONG next; BOOLEAN accepted = FALSE, full = FALSE;
            /* Same single FIFO lock/copy as CenFifoPush, with the link epoch
             * checked inside it. No extra packet copy or nested spin lock. */
            KeAcquireSpinLock(&w->Tx.Lock, &irql);
            next = (w->Tx.Write + 1) % CEN_FIFO_COUNT;
            if (w->Connected && !w->Stopping && generation == w->LinkGeneration) {
                full = next == w->Tx.Read;
                if (!full) {
                    w->Tx.Packets[w->Tx.Write].Length = length;
                    RtlCopyMemory(w->Tx.Packets[w->Tx.Write].Bytes, q->Packet.Bytes, length);
                    w->Tx.Write = next; accepted = TRUE;
                }
            }
            KeReleaseSpinLock(&w->Tx.Lock, irql);
            if (full) {
                InterlockedExchange(&w->TxBlocked,1);break;
            }
            if (accepted) submitted = TRUE;
            else packet->Ignore = 1;
        } else packet->Ignore = 1;
        /* Ownership transfers after copying into bounded driver storage.
         * Firmware completion statistics are recorded separately. */
        fragmentEnd = fi; index = NetRingIncrementIndex(packets, index);
    }
    packets->BeginIndex = packets->NextIndex = index;
    fragments->BeginIndex = fragments->NextIndex = fragmentEnd;
    if(submitted)CenServiceNotify(&w->Service,MAXULONG);
}
VOID WifiAdvanceRx(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device;
    const NET_RING_COLLECTION *rings = NetRxQueueGetRingCollection(Queue);
    NET_RING *packets = NetRingCollectionGetPacketRing(rings);
    NET_RING *fragments = NetRingCollectionGetFragmentRing(rings);
    ULONG pi = packets->BeginIndex, fi = fragments->BeginIndex;
    if (q->Cancelled) { WifiCancel(Queue); return; }
    while (pi != packets->EndIndex && fi != fragments->EndIndex && CenFifoPeek(&w->Rx, &q->Packet)) {
        NET_PACKET *p = NetRingGetPacketAtIndex(packets, pi);
        NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fragments, fi);
        NET_FRAGMENT_VIRTUAL_ADDRESS *va = NetExtensionGetFragmentVirtualAddress(&w->RxVa, fi);
        RtlZeroMemory(p, sizeof(*p));
        p->FragmentIndex = fi; p->FragmentCount = 1;
        if (!va || !va->VirtualAddress || q->Packet.Length > f->Capacity) {
            p->Ignore = 1; f->ValidLength = 0;
            InterlockedIncrement((volatile LONG *)&w->RxDropped);
        } else {
            RtlCopyMemory(va->VirtualAddress, q->Packet.Bytes, q->Packet.Length);
            f->Offset = 0; f->ValidLength = q->Packet.Length;
            InterlockedIncrement((volatile LONG *)&w->RxDelivered);
        }
        CenFifoPop(&w->Rx); pi = NetRingIncrementIndex(packets, pi); fi = NetRingIncrementIndex(fragments, fi);
    }
    /* Bounce buffers are already complete; both indices move together. The
     * OS receives ownership through BeginIndex, not merely NextIndex. */
    packets->NextIndex = packets->BeginIndex = pi;
    fragments->NextIndex = fragments->BeginIndex = fi;
}
static NTSTATUS WifiCreateQueue(WIFI_DEVICE *W, PVOID Init, BOOLEAN Receive) {
    WDF_OBJECT_ATTRIBUTES attributes; NET_PACKET_QUEUE_CONFIG config;
    NET_EXTENSION_QUERY query; NETPACKETQUEUE queue; NTSTATUS status;
    NET_PACKET_QUEUE_CONFIG_INIT(&config, Receive ? WifiAdvanceRx : WifiAdvanceTx, WifiNotify, WifiCancel);
    config.EvtStart = WifiQueueStart; config.EvtStop = WifiQueueStop;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WIFI_QUEUE);
    status = Receive ? NetRxQueueCreate((NETRXQUEUE_INIT *)Init, &attributes, &config, &queue) :
        NetTxQueueCreate((NETTXQUEUE_INIT *)Init, &attributes, &config, &queue);
    if (!NT_SUCCESS(status)) return status;
    WifiQueueGet(queue)->Device = W; WifiQueueGet(queue)->Receive = Receive;
    NET_EXTENSION_QUERY_INIT(&query, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    if (Receive) NetRxQueueGetExtension(queue, &query, &W->RxVa);
    else NetTxQueueGetExtension(queue, &query, &W->TxVa);
    return STATUS_SUCCESS;
}
NTSTATUS WifiCreateTx(NETADAPTER Adapter, NETTXQUEUE_INIT *Init) {
    return WifiCreateQueue(WifiAdapterGet(Adapter)->Device, Init, FALSE);
}
NTSTATUS WifiCreateRx(NETADAPTER Adapter, NETRXQUEUE_INIT *Init) {
    return WifiCreateQueue(WifiAdapterGet(Adapter)->Device, Init, TRUE);
}

VOID WifiIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength, size_t InputLength, ULONG Code) {
    WIFI_DEVICE *w = WifiGet(WdfIoQueueGetDevice(Queue));
    PVOID output = NULL, input = NULL; SIZE_T size = 0; ULONG_PTR info = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    UNREFERENCED_PARAMETER(InputLength); UNREFERENCED_PARAMETER(OutputLength);
    WdfWaitLockAcquire(w->Bus.Lock, NULL);
    switch (Code) {
    case IOCTL_CEN_WIFI_STATUS: {
        CEN_WIFI_STATUS *s;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*s), (PVOID *)&s, &size);
        if (!NT_SUCCESS(status)) break;
        RtlZeroMemory(s, sizeof(*s)); s->Version = CEN_WIFI_ABI;
        s->Ready = w->Ready; s->Connected = w->Connected; s->Faulted = w->Bus.Faulted;
        s->LastStatus = w->Bus.LastError; s->TxSubmitted = w->TxSubmitted; s->TxCompleted = w->TxCompleted;
        s->TxFailed = w->TxFailed; s->RxDelivered = w->RxDelivered; s->RxDropped = w->RxDropped;
        s->Country[0]=w->Country[0];s->Country[1]=w->Country[1];s->CountryConfigured=w->Country[2];
        info = sizeof(*s); break;
    }
    case IOCTL_CEN_WIFI_DIAGNOSTIC: {
        CEN_WIFI_DIAGNOSTIC *d;
        status=WdfRequestRetrieveOutputBuffer(Request,sizeof(*d),(PVOID *)&d,&size);
        if(!NT_SUCCESS(status))break;
        RtlZeroMemory(d,sizeof(*d));d->Version=1;d->InitPhase=w->InitPhase;
        d->LastCommand=w->LastCommand;d->MainHead=w->Bus.MainHead;d->MainTag=w->Bus.MainTag;
        d->CommandHead=w->CommandHead;d->Sequence=w->Sequence;d->ReplyCommand=w->ReplyCommand;
        d->ReplyStatus=w->ReplyStatus;d->ReplySequence=w->ReplySequence;d->DataReady=w->DataReady;
        info=sizeof(*d);break;
    }
    case IOCTL_CEN_WIFI_FILTER_INFO: {
        CEN_WIFI_FILTER_INFO *d;
        status=WdfRequestRetrieveOutputBuffer(Request,sizeof(*d),(PVOID *)&d,&size);
        if(!NT_SUCCESS(status))break;
        d->Version=1;d->PacketFilter=(ULONG)InterlockedCompareExchange(&w->PacketFilter,0,0);
        d->Changes=(ULONG)InterlockedCompareExchange(&w->FilterChanges,0,0);
        d->MulticastCount=(ULONG)InterlockedCompareExchange(&w->MulticastCount,0,0);
        info=sizeof(*d);break;
    }
    case IOCTL_CEN_WIFI_SESSION_INFO: {
        CEN_WIFI_SESSION_INFO *d; ULONG i;
        status=WdfRequestRetrieveOutputBuffer(Request,sizeof(*d),(PVOID *)&d,&size);
        if(!NT_SUCCESS(status))break;
        RtlZeroMemory(d,sizeof(*d));d->Version=1;
        d->Generation=(ULONG)InterlockedCompareExchange(&w->LinkGeneration,0,0);
        d->UsedSession=w->UsedSession;d->DisconnectPending=w->DisconnectPending;
        d->DisconnectEvents=w->DisconnectEvents;d->DisconnectCount=w->DisconnectCount;
        d->ReplyWireCommand=w->ReplyWireCommand;d->LastDisconnectStatus=w->LastDisconnectStatus;
        for(i=0;i<RTL_NUMBER_OF(w->TxBusy);++i)d->OutstandingTx+=!!w->TxBusy[i];
        info=sizeof(*d);break;
    }
    case IOCTL_CEN_WIFI_PROGRESS: {
        CEN_WIFI_PROGRESS *d;
        status=WdfRequestRetrieveOutputBuffer(Request,sizeof(*d),(PVOID *)&d,&size);
        if(!NT_SUCCESS(status))break;
        *d=w->Progress;d->Version=1;info=sizeof(*d);break;
    }
    case IOCTL_CEN_WIFI_LOG_INFO: {
        CEN_WIFI_LOG_INFO *d;
        status=WdfRequestRetrieveOutputBuffer(Request,sizeof(*d),(PVOID *)&d,&size);
        if(!NT_SUCCESS(status))break;
        RtlZeroMemory(d,sizeof(*d));d->Version=1;d->Requested=w->FirmwareLog;
        d->Attempted=w->LogAttempted;d->Ready=w->LogReady;d->Status=w->LogStatus;
        if(w->LogAttempted && w->Bus.Window.Va && w->Bus.Window.Length>=0x1400000) {
            d->Bytes=0x400000;d->Ipa=MmGetPhysicalAddress(w->Bus.Window.Va+0x1000000).QuadPart;
        }
        info=sizeof(*d);break;
    }
    case IOCTL_CEN_WIFI_SET_COUNTRY:
        status=WdfRequestRetrieveInputBuffer(Request,2,&input,&size);
        if(NT_SUCCESS(status))status=size==2?WifiSetCountry(w,input):STATUS_INVALID_BUFFER_SIZE;
        break;
    case IOCTL_CEN_WIFI_SCAN:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(w->Scan), &output, &size);
        if (NT_SUCCESS(status)) status = WifiScan(w);
        if (NT_SUCCESS(status)) { RtlCopyMemory(output, &w->Scan, sizeof(w->Scan)); info = sizeof(w->Scan); }
        break;
    case IOCTL_CEN_WIFI_CONNECT:
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(CEN_WIFI_CONNECT), &input, &size);
        if (NT_SUCCESS(status)) {
            status = size == sizeof(CEN_WIFI_CONNECT) ? WifiConnect(w, input) : STATUS_INVALID_BUFFER_SIZE;
            RtlSecureZeroMemory(input, size);
        }
        break;
    case IOCTL_CEN_WIFI_DISCONNECT:
        status = w->Ready ? WifiDisconnect(w) : STATUS_DEVICE_NOT_READY; break;
    default: status = STATUS_INVALID_DEVICE_REQUEST; break;
    }
    if (!NT_SUCCESS(status) && !w->Bus.Faulted) w->Bus.LastError = status;
    WdfWaitLockRelease(w->Bus.Lock);
    WdfRequestCompleteWithInformation(Request, status, info);
}

static NTSTATUS WifiCreateAdapter(WIFI_DEVICE *W) {
    NETADAPTER_INIT *init = NetAdapterInitAllocate(W->Bus.Device);
    WDF_OBJECT_ATTRIBUTES attributes; NET_ADAPTER_DATAPATH_CALLBACKS callbacks;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES link; NET_ADAPTER_LINK_LAYER_ADDRESS address;
    NET_ADAPTER_TX_CAPABILITIES tx; NET_ADAPTER_RX_CAPABILITIES rx;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES filters;
    NTSTATUS status;
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&callbacks, WifiCreateTx, WifiCreateRx);
    NetAdapterInitSetDatapathCallbacks(init, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WIFI_ADAPTER);
    status = NetAdapterCreate(init, &attributes, &W->Adapter);
    NetAdapterInitFree(init); if (!NT_SUCCESS(status)) return status;
    WifiAdapterGet(W->Adapter)->Device = W;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&link, 1000000000ULL, 1000000000ULL);
    NetAdapterSetLinkLayerCapabilities(W->Adapter, &link); NetAdapterSetLinkLayerMtuSize(W->Adapter, 1500);
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&address, sizeof(W->Address), W->Address);
    NetAdapterSetPermanentLinkLayerAddress(W->Adapter, &address);
    NetAdapterSetCurrentLinkLayerAddress(W->Adapter, &address);
    NET_ADAPTER_TX_CAPABILITIES_INIT(&tx, 1);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rx, CEN_MAX_PACKET, 1);
    NetAdapterSetDataPathCapabilities(W->Adapter, &tx, &rx);
    /* TCP/IP sets OID_GEN_CURRENT_PACKET_FILTER when binding. Omitting
     * these capabilities causes NetAdapterCx to reject that request. */
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&filters, WifiSetReceiveFilter);
    filters.SupportedPacketFilters = NetPacketFilterFlagDirected | NetPacketFilterFlagMulticast |
        NetPacketFilterFlagAllMulticast | NetPacketFilterFlagBroadcast | NetPacketFilterFlagPromiscuous;
    filters.MaximumMulticastAddresses = 32;
    NetAdapterSetReceiveFilterCapabilities(W->Adapter, &filters);
    WifiLink(W, FALSE); return STATUS_SUCCESS;
}
NTSTATUS WifiPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status;
    UNREFERENCED_PARAMETER(Raw);
    status = CenPrepare(&w->Bus, Device, Translated, CEN_ALPHA);
    if (!NT_SUCCESS(status)) return status;
    status = NetAdapterStart(w->Adapter);
    if (NT_SUCCESS(status)) w->AdapterStarted = TRUE;
    return status;
}
NTSTATUS WifiEnter(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous) {
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status;
    UNREFERENCED_PARAMETER(Previous);
    if (w->DataReady) return STATUS_NOT_SUPPORTED;
    WdfWaitLockAcquire(w->Bus.Lock, NULL);
    w->InitPhase=1;w->LastCommand=MAXULONG;w->StartedAtMs=CenNow();
    status = CenStart(&w->Bus); if (NT_SUCCESS(status)) status = WifiRadioStart(w);
    w->Ready = NT_SUCCESS(status); WdfWaitLockRelease(w->Bus.Lock);
    if (NT_SUCCESS(status)) {
        InterlockedExchange(&w->Stopping,0);status=CenServiceStart(&w->Bus,&w->Service);
    }
    return status;
}
NTSTATUS WifiExit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target) {
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status;
    UNREFERENCED_PARAMETER(Target);
    InterlockedExchange(&w->Stopping,1);CenServiceStop(&w->Bus,&w->Service);
    WdfWaitLockAcquire(w->Bus.Lock, NULL); w->Ready = FALSE; WifiLink(w, FALSE);
    status = CenStop(&w->Bus); WdfWaitLockRelease(w->Bus.Lock);
    return status;
}
NTSTATUS WifiRelease(WDFDEVICE Device, WDFCMRESLIST Resources) {
    WIFI_DEVICE *w = WifiGet(Device); UNREFERENCED_PARAMETER(Resources);
    InterlockedExchange(&w->Stopping,1);CenServiceStop(&w->Bus,&w->Service);
    if (w->AdapterStarted) { NetAdapterStop(w->Adapter); w->AdapterStarted = FALSE; }
    CenFifoClear(&w->Tx); CenFifoClear(&w->Rx);
    return CenRelease(&w->Bus);
}
NTSTATUS WifiAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    DECLARE_CONST_UNICODE_STRING(name, L"\\Device\\AppleCentauriWifi");
    DECLARE_CONST_UNICODE_STRING(link, L"\\DosDevices\\AppleCentauriWifi");
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    DECLARE_CONST_UNICODE_STRING(addressName, L"WifiAddress");
    DECLARE_CONST_UNICODE_STRING(countryName, L"WifiCountry");
    DECLARE_CONST_UNICODE_STRING(logName,L"FirmwareLog");
    WDFDEVICE device; WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queue; WIFI_DEVICE *w; NTSTATUS status;
    status = WifiStartupStatus(Driver,1,NetDeviceInitConfig(Init)); if (!NT_SUCCESS(status)) return status;
    status = WifiStartupStatus(Driver,2,WdfDeviceInitAssignName(Init, &name)); if (!NT_SUCCESS(status)) return status;
    status = WifiStartupStatus(Driver,3,WdfDeviceInitAssignSDDLString(Init, &sddl)); if (!NT_SUCCESS(status)) return status;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = WifiPrepare; callbacks.EvtDeviceReleaseHardware = WifiRelease;
    callbacks.EvtDeviceD0Entry = WifiEnter; callbacks.EvtDeviceD0Exit = WifiExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WIFI_DEVICE);
    status = WifiStartupStatus(Driver,4,WdfDeviceCreate(&Init, &attributes, &device)); if (!NT_SUCCESS(status)) return status;
    w = WifiGet(device); w->Bus.Device = device; w->Stopping = 1;
    KeInitializeSpinLock(&w->QueueLock); CenFifoInitialize(&w->Tx); CenFifoInitialize(&w->Rx);
    status = WifiStartupStatus(Driver,5,CenReadAddress(device, &addressName, w->Address)); if (!NT_SUCCESS(status)) return status;
    if (w->Address[0] & 1) return STATUS_INVALID_PARAMETER;
    status=WifiStartupStatus(Driver,6,CenReadBinary(device,&countryName,w->Country,2));
    if(NT_SUCCESS(status)) {
        if(w->Country[0]<'A' || w->Country[0]>'Z' || w->Country[1]<'A' || w->Country[1]>'Z')
            return STATUS_INVALID_PARAMETER;
        w->Country[2]=1;
    } else if(status!=STATUS_OBJECT_NAME_NOT_FOUND && status!=STATUS_OBJECT_PATH_NOT_FOUND) return status;
    status=CenReadBinary(device,&logName,&w->FirmwareLog,sizeof(w->FirmwareLog));
    if(!NT_SUCCESS(status) && status!=STATUS_OBJECT_NAME_NOT_FOUND && status!=STATUS_OBJECT_PATH_NOT_FOUND)return status;
    if(w->FirmwareLog>1)return STATUS_INVALID_PARAMETER;
    /* No invented regulatory region. The adapter may initialize without one;
     * scan/association remain unavailable until SET_COUNTRY succeeds. */
    status = WifiStartupStatus(Driver,7,WifiCreateAdapter(w)); if (!NT_SUCCESS(status)) return status;
    status = WifiStartupStatus(Driver,8,WdfDeviceCreateSymbolicLink(device, &link)); if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.EvtIoDeviceControl = WifiIoctl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WifiStartupStatus(Driver,9,WdfIoQueueCreate(device, &queue, &attributes, &w->ControlQueue));
    if (!NT_SUCCESS(status)) return status;
    return WifiStartupStatus(Driver,10,CenServiceCreate(device,&w->Service,WifiService,w));
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config; WDF_DRIVER_CONFIG_INIT(&config, WifiAdd);
    return WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
