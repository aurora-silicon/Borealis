/* SPDX-License-Identifier: MIT */
#include "CentauriTransport.h"
#define CEN_LEASE_BUFFERS 32
static const GUID NativeGuid=CEN_NATIVE_GUID_INIT;
/* Software transport bus: child functions use the native provider, not PCI configuration space. */
static const GUID NativeBusGuid={0xe67a0f89,0xf084,0x46ab,{0x99,0x9f,0x29,0x30,0x97,0x93,0x2a,0xa2}};
typedef struct _CEN_TRANSPORT {
    WDFDEVICE Device, Child;
    WDFWAITLOCK Lock;
    KSPIN_LOCK NotifyLock;
    CEN_RADIO_FUNCTION *Radio;
    CEN_OWNER_LINK *Link;
    struct {
        BOOLEAN Active, Published, Quarantined, RootHeld;
        CEN_OWNER_INTERFACE Owner;
        CEN_BOOT_OWNER *Boot;
        CEN_DMA Buffers[CEN_LEASE_BUFFERS];
        ULONG Count;
    } Lease;
    volatile LONG Online;
    PKEVENT Event;
    CEN_NATIVE_NOTIFY Notify;
    PVOID NotifyContext;
} CEN_TRANSPORT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CEN_TRANSPORT,TransportGet);
static VOID NativeReference(PVOID Context) { WdfObjectReference(((CEN_TRANSPORT *)Context)->Device); }
static VOID NativeDereference(PVOID Context) { WdfObjectDereference(((CEN_TRANSPORT *)Context)->Device); }
static BOOLEAN NativeOnline(PVOID Lease)
{ return InterlockedCompareExchange(&((CEN_TRANSPORT *)Lease)->Online,0,0)!=0; }
static BOOLEAN Live(CEN_TRANSPORT *T)
{
    return T->Lease.Active && !T->Lease.Quarantined && T->Radio->Bar &&
        T->Radio->Boot==T->Lease.Boot && InterlockedCompareExchange(&T->Radio->Ready,0,0);
}
static LONG FindBuffer(CEN_TRANSPORT *T,CEN_DMA *B)
{
    if(!B || !B->Token)return -1;
    for(ULONG i=0;i<CEN_LEASE_BUFFERS;i++) {
        CEN_DMA *saved=&T->Lease.Buffers[i];
        if(saved->Token==B->Token && saved->Va==B->Va &&
            saved->DeviceAddress==B->DeviceAddress && saved->Length==B->Length)return (LONG)i;
    }
    return -1;
}
static NTSTATUS NativeAcquire(PVOID Context,ULONG Function,PVOID *Lease,CEN_NATIVE_RESOURCES *Resources)
{
    CEN_TRANSPORT *t=Context;CEN_BOOT_OWNER *boot;NTSTATUS status=STATUS_DEVICE_NOT_READY;
    if(!Lease || !Resources || Function!=t->Radio->Role)return STATUS_INVALID_PARAMETER;
    *Lease=NULL;RtlZeroMemory(Resources,sizeof(*Resources));
    WdfWaitLockAcquire(t->Lock,NULL);
    if(t->Lease.Active) { status=STATUS_DEVICE_BUSY;goto done; }
    boot=t->Radio->Boot;
    if(!boot || !t->Link->Held || !t->Radio->Bar)goto done;
    status=t->Link->Interface.LockRuntime(t->Link->Interface.Header.Context,boot);
    if(!NT_SUCCESS(status))goto done;
    if(boot->Runtime.Phase!=9 || !NT_SUCCESS(boot->Runtime.Status) ||
        READ_REGISTER_ULONG((PULONG)(t->Radio->Bar+(Function==1?8:0x18)))!=2 ||
        READ_REGISTER_ULONG((PULONG)(t->Radio->Bar+(Function==1?0xc:0)))!=0) {
        status=STATUS_DEVICE_NOT_READY;
    } else {
        RtlZeroMemory(&t->Lease,sizeof(t->Lease));
        t->Lease.Owner=t->Link->Interface;t->Lease.Boot=boot;
        t->Lease.Owner.Header.InterfaceReference(t->Lease.Owner.Header.Context);
        t->Lease.RootHeld=TRUE;t->Lease.Active=TRUE;WdfObjectReference(t->Device);
        InterlockedExchange(&t->Online,1);
        /* Bootstrap has completed; subsequent radio IRQs wake the frontend. */
        InterlockedExchangePointer((PVOID volatile *)&t->Radio->BootEvent,NULL);
        Resources->Bar=t->Radio->Bar;Resources->BarLength=t->Radio->BarLength;
        Resources->Function=Function;Resources->ChipId=0x6050;Resources->BoardId=714;
        Resources->FirmwareProfile=CEN_NATIVE_PROFILE_27;*Lease=t;status=STATUS_SUCCESS;
    }
    t->Link->Interface.UnlockRuntime(t->Link->Interface.Header.Context);
done:
    WdfWaitLockRelease(t->Lock);return status;
}
static NTSTATUS NativeAllocate(PVOID Lease,SIZE_T Length,CEN_DMA *Buffer)
{
    CEN_TRANSPORT *t=Lease;NTSTATUS status=STATUS_DEVICE_NOT_READY;ULONG slot;
    if(!Buffer || Buffer->Token || !Length || Length>0x4000000)return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(t->Lock,NULL);
    if(!Live(t))goto done;
    for(slot=0;slot<CEN_LEASE_BUFFERS;slot++)if(!t->Lease.Buffers[slot].Token)break;
    if(slot==CEN_LEASE_BUFFERS) { status=STATUS_INSUFFICIENT_RESOURCES;goto done; }
    status=CenDartAllocate(t->Lease.Boot->Dart,t->Radio->Role+1,Length,Buffer);
    if(NT_SUCCESS(status)) { t->Lease.Buffers[slot]=*Buffer;++t->Lease.Count; }
done:
    WdfWaitLockRelease(t->Lock);return status;
}
static NTSTATUS NativePublish(PVOID Lease,CEN_DMA *Buffer)
{
    CEN_TRANSPORT *t=Lease;NTSTATUS status=STATUS_DEVICE_NOT_READY;
    WdfWaitLockAcquire(t->Lock,NULL);
    if(Live(t) && FindBuffer(t,Buffer)>=0) {
        /* Conservative before the publication attempt: a failed/partial DART
         * transition cannot permit caller-side free/retry with a stale token. */
        t->Lease.Published=TRUE;status=CenDartPublish(t->Lease.Boot->Dart,Buffer);
        if(!NT_SUCCESS(status)) {t->Lease.Quarantined=TRUE;InterlockedExchange(&t->Online,0);}
    }
    WdfWaitLockRelease(t->Lock);return status;
}
static NTSTATUS NativeFree(PVOID Lease,CEN_DMA *Buffer)
{
    CEN_TRANSPORT *t=Lease;NTSTATUS status=STATUS_DEVICE_NOT_READY;LONG slot;
    WdfWaitLockAcquire(t->Lock,NULL);
    slot=FindBuffer(t,Buffer);
    if(Live(t) && !t->Lease.Published && slot>=0) {
        status=CenDartFreeUnpublished(t->Lease.Boot->Dart,Buffer);
        if(NT_SUCCESS(status)) { RtlZeroMemory(&t->Lease.Buffers[slot],sizeof(CEN_DMA));--t->Lease.Count; }
        else {t->Lease.Quarantined=TRUE;InterlockedExchange(&t->Online,0);}
    }
    WdfWaitLockRelease(t->Lock);return status;
}
static NTSTATUS NativeSetNotification(PVOID Lease,PKEVENT Event,CEN_NATIVE_NOTIFY Notify,PVOID Context)
{
    CEN_TRANSPORT *t=Lease;KIRQL irql;NTSTATUS status=STATUS_SUCCESS;
    WdfWaitLockAcquire(t->Lock,NULL);
    if((Event || Notify) && !Live(t)) {status=STATUS_DEVICE_NOT_READY;goto done;}
    KeAcquireSpinLock(&t->NotifyLock,&irql);
    t->Event=Event;t->Notify=Notify;t->NotifyContext=Context;
    KeReleaseSpinLock(&t->NotifyLock,irql);
done:
    WdfWaitLockRelease(t->Lock);return status;
}
static NTSTATUS NativeRelease(PVOID Lease)
{
    CEN_TRANSPORT *t=Lease;CEN_OWNER_INTERFACE owner;BOOLEAN root=FALSE,release=FALSE;
    NTSTATUS status=STATUS_SUCCESS;KIRQL irql;
    WdfWaitLockAcquire(t->Lock,NULL);
    KeAcquireSpinLock(&t->NotifyLock,&irql);
    t->Event=NULL;t->Notify=NULL;t->NotifyContext=NULL;
    KeReleaseSpinLock(&t->NotifyLock,irql);
    if(!t->Lease.Active)status=STATUS_INVALID_DEVICE_STATE;
    else if(t->Lease.Published || t->Lease.Quarantined || t->Lease.Count)status=STATUS_DEVICE_BUSY;
    else {
        owner=t->Lease.Owner;root=t->Lease.RootHeld;release=TRUE;InterlockedExchange(&t->Online,0);
        RtlZeroMemory(&t->Lease,sizeof(t->Lease));
    }
    WdfWaitLockRelease(t->Lock);
    if(root)owner.Header.InterfaceDereference(owner.Header.Context);
    if(release)WdfObjectDereference(t->Device);
    return status;
}
NTSTATUS CenTransportCreate(WDFDEVICE Device,CEN_RADIO_FUNCTION *Radio,CEN_OWNER_LINK *Owner)
{
    WDF_OBJECT_ATTRIBUTES attributes;CEN_TRANSPORT *t;NTSTATUS status;
    PNP_BUS_INFORMATION bus={0};
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,CEN_TRANSPORT);
    status=WdfObjectAllocateContext(Device,&attributes,(PVOID *)&t);if(!NT_SUCCESS(status))return status;
    t->Device=Device;t->Radio=Radio;t->Link=Owner;KeInitializeSpinLock(&t->NotifyLock);
    bus.BusTypeGuid=NativeBusGuid;bus.LegacyBusType=PNPBus;bus.BusNumber=Radio->Role;
    WdfDeviceSetBusInformationForChildren(Device,&bus);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);attributes.ParentObject=Device;
    return WdfWaitLockCreate(&attributes,&t->Lock);
}
NTSTATUS CenTransportExpose(WDFDEVICE Device)
{
    CEN_TRANSPORT *t=TransportGet(Device);PWDFDEVICE_INIT init=NULL;WDFDEVICE child=NULL;
    CEN_NATIVE_INTERFACE interface={0};WDF_QUERY_INTERFACE_CONFIG query;
    WDF_OBJECT_ATTRIBUTES attributes;UNICODE_STRING id,instance,description,location;
    CEN_BOOT_OWNER *boot;NTSTATUS status=STATUS_DEVICE_NOT_READY;
    WdfWaitLockAcquire(t->Lock,NULL);
    if(t->Child) {status=STATUS_SUCCESS;goto done;}
    boot=t->Radio->Boot;if(!boot || !t->Link->Held)goto done;
    status=t->Link->Interface.LockRuntime(t->Link->Interface.Header.Context,boot);
    if(!NT_SUCCESS(status))goto done;
    status=(boot->Runtime.Phase==9 && NT_SUCCESS(boot->Runtime.Status))?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
    t->Link->Interface.UnlockRuntime(t->Link->Interface.Header.Context);
    if(!NT_SUCCESS(status))goto done;
    init=WdfPdoInitAllocate(Device);if(!init) {status=STATUS_INSUFFICIENT_RESOURCES;goto done;}
    RtlInitUnicodeString(&id,t->Radio->Role==1?L"AURORA\\CENTAURI_ALPHA":L"AURORA\\CENTAURI_BETA");
    RtlInitUnicodeString(&instance,L"0");
    RtlInitUnicodeString(&description,t->Radio->Role==1?L"Apple N1 Wi-Fi transport":L"Apple N1 Bluetooth transport");
    RtlInitUnicodeString(&location,L"Apple N1 native PCI transport");
    status=WdfPdoInitAssignDeviceID(init,&id);if(!NT_SUCCESS(status))goto done;
    status=WdfPdoInitAddHardwareID(init,&id);if(!NT_SUCCESS(status))goto done;
    status=WdfPdoInitAssignInstanceID(init,&instance);if(!NT_SUCCESS(status))goto done;
    status=WdfPdoInitAddDeviceText(init,&description,&location,0x409);if(!NT_SUCCESS(status))goto done;
    WdfPdoInitSetDefaultLocale(init,0x409);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    status=WdfDeviceCreate(&init,&attributes,&child);if(!NT_SUCCESS(status))goto done;
    interface.Header.Size=sizeof(interface);interface.Header.Version=CEN_NATIVE_VERSION;
    interface.Header.Context=t;interface.Header.InterfaceReference=NativeReference;interface.Header.InterfaceDereference=NativeDereference;
    interface.Acquire=NativeAcquire;interface.IsOnline=NativeOnline;interface.Allocate=NativeAllocate;interface.Publish=NativePublish;
    interface.FreeUnpublished=NativeFree;interface.SetNotification=NativeSetNotification;interface.Release=NativeRelease;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&interface,&NativeGuid,NULL);
    status=WdfDeviceAddQueryInterface(child,&query);if(!NT_SUCCESS(status))goto done;
    status=WdfFdoAddStaticChild(Device,child);
    if(NT_SUCCESS(status)) {t->Child=child;child=NULL;}
done:
    if(init)WdfDeviceInitFree(init);
    if(child)WdfObjectDelete(child);
    WdfWaitLockRelease(t->Lock);return status;
}
VOID CenTransportInterrupt(WDFDEVICE Device,ULONG Messages)
{
    CEN_TRANSPORT *t=TransportGet(Device);KIRQL irql;
    KeAcquireSpinLock(&t->NotifyLock,&irql);
    if(t->Event)KeSetEvent(t->Event,IO_NO_INCREMENT,FALSE);
    if(t->Notify)t->Notify(t->NotifyContext,Messages);
    KeReleaseSpinLock(&t->NotifyLock,irql);
}
BOOLEAN CenTransportHasLease(WDFDEVICE Device)
{
    CEN_TRANSPORT *t=TransportGet(Device);BOOLEAN active;
    WdfWaitLockAcquire(t->Lock,NULL);active=t->Lease.Active;WdfWaitLockRelease(t->Lock);
    return active;
}
VOID CenTransportOffline(WDFDEVICE Device)
{
    CEN_TRANSPORT *t=TransportGet(Device);KIRQL irql;
    WdfWaitLockAcquire(t->Lock,NULL);
    InterlockedExchange(&t->Online,0);
    KeAcquireSpinLock(&t->NotifyLock,&irql);
    if(t->Event)KeSetEvent(t->Event,IO_NO_INCREMENT,FALSE);
    t->Event=NULL;t->Notify=NULL;t->NotifyContext=NULL;
    KeReleaseSpinLock(&t->NotifyLock,irql);
    if(t->Lease.Active)t->Lease.Quarantined=TRUE;
    WdfWaitLockRelease(t->Lock);
}
