/* SPDX-License-Identifier: MIT */
#include "CentauriOwner.h"
#include "CentauriTransport.h"

static const GUID CenOwnerGuid={0x79870c8b,0xe980,0x4786,{0xb3,0x48,0x9a,0x1b,0x68,0x0a,0x79,0x51}};
typedef struct _CEN_OWNER {
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    CEN_BOOT_OWNER Boot;
    WDFWORKITEM ResetWork;
    DEVICE_RESET_INTERFACE_STANDARD PendingReset;
    BOOLEAN Prepared, Ready, ActiveControl, QuarantinePinned;
} CEN_OWNER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CEN_OWNER, OwnerGet);
EVT_WDF_DEVICE_PREPARE_HARDWARE OwnerPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE OwnerReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY OwnerEnter;
EVT_WDF_DEVICE_D0_EXIT OwnerExit;
EVT_WDF_DEVICE_QUERY_REMOVE OwnerQueryRemove;
EVT_WDF_WORKITEM OwnerResetWork;

static VOID OwnerReference(PVOID Context) { WdfObjectReference(((CEN_OWNER *)Context)->Device); }
static VOID OwnerDereference(PVOID Context) { WdfObjectDereference(((CEN_OWNER *)Context)->Device); }
static NTSTATUS OwnerAcquire(PVOID Context, CEN_BOOT_OWNER **Boot)
{
    CEN_OWNER *o=Context;
    NTSTATUS status=STATUS_SUCCESS;
    if (!Boot) return STATUS_INVALID_PARAMETER;
    *Boot=NULL;
    WdfWaitLockAcquire(o->Lock,NULL);
    if (!o->Ready || o->QuarantinePinned) status=STATUS_DEVICE_NOT_READY;
    else if (o->ActiveControl) status=STATUS_DEVICE_BUSY;
    else { o->ActiveControl=TRUE;++o->Boot.BindCount;*Boot=&o->Boot; }
    WdfWaitLockRelease(o->Lock);
    return status;
}
static VOID OwnerRelease(PVOID Context, CEN_BOOT_OWNER *Boot)
{
    CEN_OWNER *o=Context;
    WdfWaitLockAcquire(o->Lock,NULL);
    if (Boot==&o->Boot) o->ActiveControl=FALSE;
    WdfWaitLockRelease(o->Lock);
}

/* The work item belongs to the persistent ACPI owner. It holds its own
 * PCI reset-interface reference, so a Control FDO removal cannot invalidate
 * the callback while Windows rebuilds that PCI device stack. */
VOID OwnerResetWork(WDFWORKITEM Work)
{
    CEN_OWNER *o=OwnerGet(WdfWorkItemGetParentObject(Work));
    DEVICE_RESET_INTERFACE_STANDARD reset;
    NTSTATUS status;
    WdfWaitLockAcquire(o->Lock,NULL);
    reset=o->PendingReset;
    WdfWaitLockRelease(o->Lock);
    status=reset.DeviceReset(reset.Context,PlatformLevelDeviceReset,0,NULL);
    reset.InterfaceDereference(reset.Context);
    WdfWaitLockAcquire(o->Lock,NULL);
    RtlZeroMemory(&o->PendingReset,sizeof(o->PendingReset));
    o->Boot.ResetRequestStatus=status;
    InterlockedExchange(&o->Boot.ResetRequestState,2);
    WdfWaitLockRelease(o->Lock);
}
static NTSTATUS OwnerRequestReset(PVOID Context, CEN_BOOT_OWNER *Boot,
    const DEVICE_RESET_INTERFACE_STANDARD *Reset)
{
    CEN_OWNER *o=Context;
    NTSTATUS status=STATUS_INVALID_DEVICE_STATE;
    if (!Reset || !Reset->InterfaceReference || !Reset->InterfaceDereference ||
        !Reset->DeviceReset || !(Reset->SupportedResetTypes&(1u<<PlatformLevelDeviceReset)))
        return STATUS_NOT_SUPPORTED;
    WdfWaitLockAcquire(o->Lock,NULL);
    if (Boot==&o->Boot && o->Ready && o->ActiveControl && !o->QuarantinePinned &&
        Boot->Rom.Published && NT_SUCCESS(Boot->Rom.Status) &&
        !InterlockedCompareExchange(&Boot->ResetRequestState,0,0)) {
        o->PendingReset=*Reset;
        Reset->InterfaceReference(Reset->Context);
        Boot->ResetRequestStatus=STATUS_PENDING;
        InterlockedExchange(&Boot->ResetRequestState,1);
        WdfWorkItemEnqueue(o->ResetWork);
        status=STATUS_SUCCESS; /* accepted, not proof the reset completed */
    }
    WdfWaitLockRelease(o->Lock);
    return status;
}

static NTSTATUS OwnerRegisterRadio(PVOID Context,CEN_RADIO_FUNCTION *Radio)
{
    CEN_OWNER *o=Context;NTSTATUS status=STATUS_DEVICE_NOT_READY;
    if (!Radio || Radio->Role<1 || Radio->Role>2) return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(o->Lock,NULL);
    if (o->Ready && !o->QuarantinePinned && !o->Boot.Radio[Radio->Role-1]) {
        o->Boot.Radio[Radio->Role-1]=Radio;
        Radio->BootEvent=&o->Boot.RadioEvent;Radio->Boot=&o->Boot;
        status=STATUS_SUCCESS;
    }
    WdfWaitLockRelease(o->Lock);return status;
}
static VOID OwnerUnregisterRadio(PVOID Context,CEN_RADIO_FUNCTION *Radio)
{
    CEN_OWNER *o=Context;
    WdfWaitLockAcquire(o->Lock,NULL);
    if (Radio && Radio->Role>=1 && Radio->Role<=2 && o->Boot.Radio[Radio->Role-1]==Radio) {
        o->Boot.Radio[Radio->Role-1]=NULL;Radio->BootEvent=NULL;Radio->Boot=NULL;
    }
    WdfWaitLockRelease(o->Lock);
}
static VOID OwnerRadioReady(PVOID Context,CEN_RADIO_FUNCTION *Radio,BOOLEAN Ready)
{
    CEN_OWNER *o=Context;
    WdfWaitLockAcquire(o->Lock,NULL);
    InterlockedExchange(&Radio->Ready,Ready?1:0);
    KeSetEvent(&o->Boot.RadioEvent,IO_NO_INCREMENT,FALSE);
    WdfWaitLockRelease(o->Lock);
}
static VOID OwnerRadioSnapshot(PVOID Context,CEN_RADIO_STATUS Status[2])
{
    CEN_OWNER *o=Context;
    WdfWaitLockAcquire(o->Lock,NULL);
    RtlZeroMemory(Status,2*sizeof(*Status));
    for(ULONG i=0;i<2;i++) {
        CEN_RADIO_FUNCTION *r=o->Boot.Radio[i];
        if(!r)continue;
        Status[i].Identity=r->Identity;Status[i].Ready=(ULONG)InterlockedCompareExchange(&r->Ready,0,0);
        Status[i].Messages=r->Messages;Status[i].Interrupts=(ULONG)InterlockedCompareExchange(&r->Interrupts,0,0);
        Status[i].CpuBar=r->CpuBar;Status[i].BarLength=r->BarLength;
        if(Status[i].Ready && r->Bar) {
            Status[i].ExecutionStage=READ_REGISTER_ULONG((PULONG)(r->Bar+(i?0x18:8)));
            Status[i].IpcState=READ_REGISTER_ULONG((PULONG)(r->Bar+(i?0:0xc)));
        }
    }
    WdfWaitLockRelease(o->Lock);
}
static NTSTATUS OwnerLockRuntime(PVOID Context,CEN_BOOT_OWNER *Boot)
{
    CEN_OWNER *o=Context;
    WdfWaitLockAcquire(o->Lock,NULL);
    if (Boot!=&o->Boot || !o->Ready || !o->ActiveControl || o->QuarantinePinned ||
        !Boot->Radio[0] || !Boot->Radio[1] ||
        !InterlockedCompareExchange(&Boot->Radio[0]->Ready,0,0) ||
        !InterlockedCompareExchange(&Boot->Radio[1]->Ready,0,0)) {
        WdfWaitLockRelease(o->Lock);return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS; /* Caller holds the resource lifetime lock. */
}
static VOID OwnerUnlockRuntime(PVOID Context) { WdfWaitLockRelease(((CEN_OWNER *)Context)->Lock); }

static NTSTATUS OwnerExposeRadios(PVOID Context,CEN_BOOT_OWNER *Boot,ULONG *Mask)
{
    CEN_OWNER *o=Context;WDFDEVICE devices[2];NTSTATUS status;
    if(!Mask)return STATUS_INVALID_PARAMETER;
    *Mask=0;status=OwnerLockRuntime(Context,Boot);if(!NT_SUCCESS(status))return status;
    if(Boot->Runtime.Phase!=9 || !NT_SUCCESS(Boot->Runtime.Status)) {
        OwnerUnlockRuntime(Context);return STATUS_DEVICE_NOT_READY;
    }
    for(ULONG i=0;i<2;i++) {devices[i]=Boot->Radio[i]->Device;WdfObjectReference(devices[i]);}
    OwnerUnlockRuntime(Context);
    status=STATUS_SUCCESS;
    for(ULONG i=0;i<2;i++) {
        NTSTATUS one=CenTransportExpose(devices[i]);
        if(NT_SUCCESS(one))*Mask|=1u<<i;else if(NT_SUCCESS(status))status=one;
        WdfObjectDereference(devices[i]);
    }
    UNREFERENCED_PARAMETER(o);return status;
}

BOOLEAN CenOwnerIsPlatform(PWDFDEVICE_INIT Init)
{
    WCHAR ids[512]={0};
    ULONG bytes=0;
    static const WCHAR wanted[]=L"ACPI\\AURO0100";
    NTSTATUS status=WdfFdoInitQueryProperty(Init,DevicePropertyHardwareID,sizeof(ids),ids,&bytes);
    if (!NT_SUCCESS(status) || bytes>sizeof(ids) || bytes<sizeof(wanted)) return FALSE;
    for (ULONG i=0;i+sizeof(wanted)/sizeof(WCHAR)<=bytes/sizeof(WCHAR);) {
        if (RtlCompareMemory(ids+i,wanted,sizeof(wanted))==sizeof(wanted)) return TRUE;
        while (i<bytes/sizeof(WCHAR) && ids[i]) ++i;
        ++i;
    }
    return FALSE;
}
NTSTATUS OwnerPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    CEN_OWNER *o=OwnerGet(Device);
    ULONG memories=0;
    UNREFERENCED_PARAMETER(Raw);
    for (ULONG i=0;i<WdfCmResourceListGetCount(Translated);i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r=WdfCmResourceListGetDescriptor(Translated,i);
        if (!r) return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (r->Type!=CmResourceTypeMemory) continue;
        if (r->u.Memory.Start.QuadPart!=0x61f04000 || r->u.Memory.Length!=0x4000)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        ++memories;
    }
    if (memories!=1 || o->QuarantinePinned) return STATUS_DEVICE_CONFIGURATION_ERROR;
    o->Prepared=TRUE;
    return STATUS_SUCCESS;
}
NTSTATUS OwnerEnter(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    CEN_OWNER *o=OwnerGet(Device);
    UNREFERENCED_PARAMETER(Previous);
    WdfWaitLockAcquire(o->Lock,NULL);
    o->Ready=o->Prepared && !o->QuarantinePinned;
    WdfWaitLockRelease(o->Lock);
    return o->Ready?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
NTSTATUS OwnerExit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    CEN_OWNER *o=OwnerGet(Device);
    UNREFERENCED_PARAMETER(Target);
    WdfWaitLockAcquire(o->Lock,NULL);o->Ready=FALSE;WdfWaitLockRelease(o->Lock);
    return STATUS_SUCCESS;
}
NTSTATUS OwnerQueryRemove(WDFDEVICE Device)
{
    CEN_OWNER *o=OwnerGet(Device);
    NTSTATUS status;
    WdfWaitLockAcquire(o->Lock,NULL);
    status=(o->ActiveControl || o->Boot.Radio[0] || o->Boot.Radio[1] || o->Boot.Rom.Published)?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
    WdfWaitLockRelease(o->Lock);
    return status;
}
NTSTATUS OwnerReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Resources)
{
    CEN_OWNER *o=OwnerGet(Device);
    NTSTATUS status=STATUS_SUCCESS;
    UNREFERENCED_PARAMETER(Resources);
    WdfWaitLockAcquire(o->Lock,NULL);
    o->Ready=o->Prepared=FALSE;
    if (o->ActiveControl || o->Boot.Radio[0] || o->Boot.Radio[1]) status=STATUS_DEVICE_BUSY;
    else if (o->Boot.Dart) {
        status=CenDartDestroy(o->Boot.Dart);
        if (NT_SUCCESS(status)) o->Boot.Dart=NULL;
    }
    /* Surprise removal cannot establish DMA quiescence. Keep the owner
     * context as well as its allocation ledger alive until platform reboot.
     * A later explicit reset implementation must discharge this quarantine. */
    if (!NT_SUCCESS(status) && !o->QuarantinePinned) {
        o->QuarantinePinned=TRUE;WdfObjectReference(Device);
    }
    WdfWaitLockRelease(o->Lock);
    return status;
}
NTSTATUS CenOwnerAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    DECLARE_CONST_UNICODE_STRING(name,L"\\Device\\AppleCentauriPlatform");
    DECLARE_CONST_UNICODE_STRING(sddl,L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_QUERY_INTERFACE_CONFIG query;
    WDF_WORKITEM_CONFIG work;
    CEN_OWNER_INTERFACE interface={0};
    CEN_OWNER *o;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(Driver);
    status=WdfDeviceInitAssignName(Init,&name);
    if (!NT_SUCCESS(status)) return status;
    status=WdfDeviceInitAssignSDDLString(Init,&sddl);
    if (!NT_SUCCESS(status)) return status;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware=OwnerPrepare;
    callbacks.EvtDeviceReleaseHardware=OwnerReleaseHardware;
    callbacks.EvtDeviceD0Entry=OwnerEnter;callbacks.EvtDeviceD0Exit=OwnerExit;
    callbacks.EvtDeviceQueryRemove=OwnerQueryRemove;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init,&callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,CEN_OWNER);
    status=WdfDeviceCreate(&Init,&attributes,&device);
    if (!NT_SUCCESS(status)) return status;
    o=OwnerGet(device);o->Device=device;
    KeInitializeEvent(&o->Boot.RadioEvent,NotificationEvent,FALSE);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);attributes.ParentObject=device;
    status=WdfWaitLockCreate(&attributes,&o->Lock);
    if (!NT_SUCCESS(status)) return status;
    WDF_WORKITEM_CONFIG_INIT(&work,OwnerResetWork);
    work.AutomaticSerialization=FALSE;
    status=WdfWorkItemCreate(&work,&attributes,&o->ResetWork);
    if (!NT_SUCCESS(status)) return status;
    interface.Header.Size=sizeof(interface);interface.Header.Version=4;
    interface.Header.Context=o;interface.Header.InterfaceReference=OwnerReference;
    interface.Header.InterfaceDereference=OwnerDereference;
    interface.Acquire=OwnerAcquire;interface.Release=OwnerRelease;
    interface.RequestReset=OwnerRequestReset;
    interface.RegisterRadio=OwnerRegisterRadio;interface.UnregisterRadio=OwnerUnregisterRadio;
    interface.RadioReady=OwnerRadioReady;interface.RadioSnapshot=OwnerRadioSnapshot;
    interface.LockRuntime=OwnerLockRuntime;interface.UnlockRuntime=OwnerUnlockRuntime;interface.ExposeRadios=OwnerExposeRadios;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&interface,&CenOwnerGuid,NULL);
    return WdfDeviceAddQueryInterface(device,&query);
}

VOID CenOwnerUnbind(CEN_OWNER_LINK *Link)
{
    if (Link->Boot) Link->Interface.Release(Link->Interface.Header.Context,Link->Boot);
    Link->Boot=NULL;
    if (Link->Held) Link->Interface.Header.InterfaceDereference(Link->Interface.Header.Context);
    Link->Held=FALSE;
    if (Link->Target) WdfObjectDelete(Link->Target);
    Link->Target=NULL;
}
NTSTATUS CenOwnerConnect(WDFDEVICE Device, CEN_OWNER_LINK *Link)
{
    DECLARE_CONST_UNICODE_STRING(name,L"\\Device\\AppleCentauriPlatform");
    WDF_IO_TARGET_OPEN_PARAMS parameters;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;
    if (Link->Target || Link->Held || Link->Boot) return STATUS_DEVICE_BUSY;
    RtlZeroMemory(&Link->Interface,sizeof(Link->Interface));
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);attributes.ParentObject=Device;
    status=WdfIoTargetCreate(Device,&attributes,&Link->Target);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&parameters,&name,FILE_READ_DATA);
    parameters.ShareAccess=FILE_SHARE_READ|FILE_SHARE_WRITE;
    status=WdfIoTargetOpen(Link->Target,&parameters);
    if (!NT_SUCCESS(status)) goto failed;
    status=WdfIoTargetQueryForInterface(Link->Target,&CenOwnerGuid,
        (PINTERFACE)&Link->Interface,sizeof(Link->Interface),4,NULL);
    if (!NT_SUCCESS(status)) goto failed;
    Link->Held=Link->Interface.Header.InterfaceDereference!=NULL;
    if (Link->Interface.Header.Size<sizeof(Link->Interface) ||
        Link->Interface.Header.Version!=4 || !Link->Held ||
        !Link->Interface.Acquire || !Link->Interface.Release || !Link->Interface.RequestReset ||
        !Link->Interface.RegisterRadio || !Link->Interface.UnregisterRadio ||
        !Link->Interface.RadioReady || !Link->Interface.RadioSnapshot || !Link->Interface.LockRuntime || !Link->Interface.UnlockRuntime || !Link->Interface.ExposeRadios) {
        status=STATUS_REVISION_MISMATCH;goto failed;
    }
    return STATUS_SUCCESS;
failed:
    CenOwnerUnbind(Link);return status;
}

NTSTATUS CenOwnerBind(WDFDEVICE Device, CEN_OWNER_LINK *Link)
{
    NTSTATUS status=CenOwnerConnect(Device,Link);
    if (!NT_SUCCESS(status)) return status;
    status=Link->Interface.Acquire(Link->Interface.Header.Context,&Link->Boot);
    if (NT_SUCCESS(status) && !Link->Boot) status=STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!NT_SUCCESS(status)) CenOwnerUnbind(Link);
    return status;
}
