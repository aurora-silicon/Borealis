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
EVT_WDF_TIMER WifiTimer;
EVT_NET_ADAPTER_CREATE_TXQUEUE WifiCreateTx;
EVT_NET_ADAPTER_CREATE_RXQUEUE WifiCreateRx;
EVT_PACKET_QUEUE_ADVANCE WifiAdvanceTx;
EVT_PACKET_QUEUE_ADVANCE WifiAdvanceRx;
EVT_PACKET_QUEUE_CANCEL WifiCancel;
EVT_PACKET_QUEUE_START WifiQueueStart;
EVT_PACKET_QUEUE_STOP WifiQueueStop;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED WifiNotify;

VOID WifiLink(WIFI_DEVICE *W, BOOLEAN Connected) {
    NET_ADAPTER_LINK_STATE state;
    W->Connected = Connected;
    if (!W->Adapter) return;
    if (Connected)
        NET_ADAPTER_LINK_STATE_INIT(&state, NDIS_LINK_SPEED_UNKNOWN,
            MediaConnectStateConnected, MediaDuplexStateFull,
            NetAdapterPauseFunctionTypeUnsupported,
            NetAdapterAutoNegotiationFlagNone);
    else NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&state);
    NetAdapterSetLinkState(W->Adapter, &state);
}

static VOID WifiWakeQueue(WIFI_DEVICE *W, BOOLEAN Receive) {
    KIRQL irql; NETPACKETQUEUE queue;
    volatile LONG *enabled = Receive ? &W->RxNotify : &W->TxNotify;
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
VOID WifiTimer(WDFTIMER Timer) {
    WIFI_DEVICE *w = WifiGet(WdfTimerGetParentObject(Timer));
    BOOLEAN fault;
    if (InterlockedCompareExchange(&w->Stopping, 0, 0)) return;
    WdfWaitLockAcquire(w->Bus.Lock, NULL);
    if (w->Bus.Running && !NT_SUCCESS(WifiPoll(w))) {
        w->Ready = FALSE; WifiLink(w, FALSE);
    }
    fault = w->Bus.Faulted;
    WdfWaitLockRelease(w->Bus.Lock);
    WifiWakeQueue(w, FALSE); WifiWakeQueue(w, TRUE);
    if (!fault && !InterlockedCompareExchange(&w->Stopping, 0, 0))
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(5));
}

VOID WifiQueueStart(NETPACKETQUEUE Queue) {
    WIFI_QUEUE *q = WifiQueueGet(Queue); WIFI_DEVICE *w = q->Device; KIRQL irql;
    q->Cancelled = FALSE;
    KeAcquireSpinLock(&w->QueueLock, &irql);
    if (q->Receive) { w->RxQueue = Queue; InterlockedExchange(&w->RxActive, 1); }
    else { w->TxQueue = Queue; InterlockedExchange(&w->TxActive, 1); }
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
    /* The passive poll is the interrupt source for this untested version.
     * Its next tick rechecks after arming and notifies at most once. */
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
    if (q->Cancelled) { WifiCancel(Queue); return; }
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
        if (valid && length >= 14 && w->Connected && !w->Stopping) {
            if (!CenFifoPush(&w->Tx, q->Packet.Bytes, length)) break;
        } else packet->Ignore = 1;
        /* Ownership transfers after copying into bounded driver storage.
         * Firmware completion statistics are recorded separately. */
        fragmentEnd = fi; index = NetRingIncrementIndex(packets, index);
    }
    packets->BeginIndex = packets->NextIndex = index;
    fragments->BeginIndex = fragments->NextIndex = fragmentEnd;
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
        info = sizeof(*s); break;
    }
    case IOCTL_CEN_WIFI_SCAN:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(w->Scan), &output, &size);
        if (NT_SUCCESS(status)) status = WifiScan(w, Request);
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
    if (!NT_SUCCESS(status)) w->Bus.LastError = status;
    WdfWaitLockRelease(w->Bus.Lock);
    WdfRequestCompleteWithInformation(Request, status, info);
}

static NTSTATUS WifiCreateAdapter(WIFI_DEVICE *W) {
    NETADAPTER_INIT *init = NetAdapterInitAllocate(W->Bus.Device);
    WDF_OBJECT_ATTRIBUTES attributes; NET_ADAPTER_DATAPATH_CALLBACKS callbacks;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES link; NET_ADAPTER_LINK_LAYER_ADDRESS address;
    NET_ADAPTER_TX_CAPABILITIES tx; NET_ADAPTER_RX_CAPABILITIES rx;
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
    status = CenStart(&w->Bus); if (NT_SUCCESS(status)) status = WifiRadioStart(w);
    w->Ready = NT_SUCCESS(status); WdfWaitLockRelease(w->Bus.Lock);
    if (NT_SUCCESS(status)) {
        InterlockedExchange(&w->Stopping, 0); WdfTimerStart(w->Timer, WDF_REL_TIMEOUT_IN_MS(5));
    }
    return status;
}
NTSTATUS WifiExit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target) {
    WIFI_DEVICE *w = WifiGet(Device); NTSTATUS status;
    UNREFERENCED_PARAMETER(Target);
    InterlockedExchange(&w->Stopping, 1); WdfTimerStop(w->Timer, TRUE);
    WdfWaitLockAcquire(w->Bus.Lock, NULL); w->Ready = FALSE; WifiLink(w, FALSE);
    status = CenStop(&w->Bus); WdfWaitLockRelease(w->Bus.Lock);
    return status;
}
NTSTATUS WifiRelease(WDFDEVICE Device, WDFCMRESLIST Resources) {
    WIFI_DEVICE *w = WifiGet(Device); UNREFERENCED_PARAMETER(Resources);
    InterlockedExchange(&w->Stopping, 1); WdfTimerStop(w->Timer, TRUE);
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
    WDFDEVICE device; WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes; WDF_TIMER_CONFIG timer;
    WDF_IO_QUEUE_CONFIG queue; WIFI_DEVICE *w; NTSTATUS status;
    UNREFERENCED_PARAMETER(Driver);
    status = NetDeviceInitConfig(Init); if (!NT_SUCCESS(status)) return status;
    status = WdfDeviceInitAssignName(Init, &name); if (!NT_SUCCESS(status)) return status;
    status = WdfDeviceInitAssignSDDLString(Init, &sddl); if (!NT_SUCCESS(status)) return status;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = WifiPrepare; callbacks.EvtDeviceReleaseHardware = WifiRelease;
    callbacks.EvtDeviceD0Entry = WifiEnter; callbacks.EvtDeviceD0Exit = WifiExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WIFI_DEVICE);
    status = WdfDeviceCreate(&Init, &attributes, &device); if (!NT_SUCCESS(status)) return status;
    w = WifiGet(device); w->Bus.Device = device; w->Stopping = 1;
    KeInitializeSpinLock(&w->QueueLock); CenFifoInitialize(&w->Tx); CenFifoInitialize(&w->Rx);
    status = CenReadAddress(device, &addressName, w->Address); if (!NT_SUCCESS(status)) return status;
    if (w->Address[0] & 1) return STATUS_INVALID_PARAMETER;
    status = CenReadBinary(device, &countryName, w->Country, 2); if (!NT_SUCCESS(status)) return status;
    if (w->Country[0] < 'A' || w->Country[0] > 'Z' || w->Country[1] < 'A' || w->Country[1] > 'Z')
        return STATUS_INVALID_PARAMETER;
    w->Country[2] = 1;
    status = WifiCreateAdapter(w); if (!NT_SUCCESS(status)) return status;
    status = WdfDeviceCreateSymbolicLink(device, &link); if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.EvtIoDeviceControl = WifiIoctl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &queue, &attributes, &w->ControlQueue);
    if (!NT_SUCCESS(status)) return status;
    WDF_TIMER_CONFIG_INIT(&timer, WifiTimer); timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfTimerCreate(&timer, &attributes, &w->Timer);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config; WDF_DRIVER_CONFIG_INIT(&config, WifiAdd);
    return WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
