/* SPDX-License-Identifier: MIT */
#include "CentauriOwner.h"
#include "CentauriTransport.h"
#include <wdmguid.h>
typedef struct _CEN_RADIO_CORE {
    CEN_RADIO_FUNCTION Function;
    CEN_OWNER_LINK Owner;
    WDFINTERRUPT Interrupt[16];
    BOOLEAN BusHeld, Registered;
    volatile LONG PendingMessages;
} CEN_RADIO_CORE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CEN_RADIO_CORE,RadioGet);
EVT_WDF_DEVICE_PREPARE_HARDWARE RadioPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE RadioRelease;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED RadioEnter;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED RadioExit;
EVT_WDF_INTERRUPT_ISR RadioInterrupt;
EVT_WDF_INTERRUPT_DPC RadioDpc;
ULONG CenRadioRole(PWDFDEVICE_INIT Init)
{
    WCHAR ids[512]={0};ULONG bytes=0;
    static const WCHAR alpha[]=L"PCI\\VEN_106B&DEV_1902",beta[]=L"PCI\\VEN_106B&DEV_1903";
    if (!NT_SUCCESS(WdfFdoInitQueryProperty(Init,DevicePropertyHardwareID,sizeof(ids),ids,&bytes)) ||
        bytes>sizeof(ids) || bytes<sizeof(alpha)) return 0;
    for (ULONG i=0;i+sizeof(alpha)/sizeof(WCHAR)<=bytes/sizeof(WCHAR);) {
        SIZE_T prefix=sizeof(alpha)-sizeof(WCHAR);
        WCHAR end=ids[i+prefix/sizeof(WCHAR)];
        if (end==0 || end==L'&') {
            if (RtlCompareMemory(ids+i,alpha,prefix)==prefix) return 1;
            if (RtlCompareMemory(ids+i,beta,prefix)==prefix) return 2;
        }
        while(i<bytes/sizeof(WCHAR) && ids[i])++i;
        ++i;
    }
    return 0;
}
static VOID RadioDrop(CEN_RADIO_CORE *R)
{
    CenTransportOffline(R->Function.Device);
    if (R->Registered) R->Owner.Interface.UnregisterRadio(R->Owner.Interface.Header.Context,&R->Function);
    R->Registered=FALSE;
    /* WDF can release a failed parent before every child's ReleaseHardware.
     * A frontend lease pins the BAR, bus reference and owner until cold reset.
     * Offline already detached notifications and barred new transport access. */
    if(CenTransportHasLease(R->Function.Device))return;
    if (R->Function.Bar) MmUnmapIoSpace(R->Function.Bar,R->Function.BarLength);
    R->Function.Bar=NULL;
    if (R->BusHeld) R->Function.Bus.InterfaceDereference(R->Function.Bus.Context);
    R->BusHeld=FALSE;
    CenOwnerUnbind(&R->Owner);
}
NTSTATUS RadioPrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Translated)
{
    CEN_RADIO_CORE *r=RadioGet(Device);CEN_RADIO_FUNCTION *f=&r->Function;
    ULONG cfg[6]={0},count=WdfCmResourceListGetCount(Translated);UINT64 bus;
    NTSTATUS status;
    status=WdfFdoQueryForInterface(Device,&GUID_BUS_INTERFACE_STANDARD,(PINTERFACE)&f->Bus,sizeof(f->Bus),1,NULL);
    if (!NT_SUCCESS(status)) return status;
    r->BusHeld=f->Bus.InterfaceDereference!=NULL;
    if (!r->BusHeld || !f->Bus.GetBusData || !f->Bus.SetBusData ||
        f->Bus.GetBusData(f->Bus.Context,PCI_WHICHSPACE_CONFIG,cfg,0,sizeof(cfg))!=sizeof(cfg) ||
        cfg[0]!=(f->Role==1?0x1902106bu:0x1903106bu) || (cfg[4]&1)) {
        status=STATUS_DEVICE_CONFIGURATION_ERROR;goto failed;
    }
    f->Identity=cfg[0];bus=cfg[4]&~15u;
    if ((cfg[4]&6)==4) bus|=(UINT64)cfg[5]<<32;
    if (WdfCmResourceListGetCount(Raw)!=count) {status=STATUS_DEVICE_CONFIGURATION_ERROR;goto failed;}
    for (ULONG i=0;i<count;i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR a=WdfCmResourceListGetDescriptor(Raw,i),b=WdfCmResourceListGetDescriptor(Translated,i);
        if (!a || !b) {status=STATUS_DEVICE_CONFIGURATION_ERROR;goto failed;}
        if (a->Type!=CmResourceTypeMemory || b->Type!=CmResourceTypeMemory || (UINT64)a->u.Memory.Start.QuadPart!=bus) continue;
        f->CpuBar=b->u.Memory.Start.QuadPart;f->BarLength=b->u.Memory.Length;
        if (f->Bar || f->BarLength<0x1080 || f->BarLength>0x1000000 ||
            !((f->CpuBar>=0xb80000000ULL && f->CpuBar+f->BarLength<=0xb84000000ULL) ||
              (f->CpuBar>=0xbc0000000ULL && f->CpuBar+f->BarLength<=0xbc0800000ULL))) {
            status=STATUS_DEVICE_CONFIGURATION_ERROR;goto failed;
        }
        f->Bar=MmMapIoSpaceEx(b->u.Memory.Start,f->BarLength,PAGE_READWRITE|PAGE_NOCACHE);
        if (!f->Bar) {status=STATUS_INSUFFICIENT_RESOURCES;goto failed;}
    }
    if (!f->Bar) {status=STATUS_DEVICE_CONFIGURATION_ERROR;goto failed;}
    status=CenOwnerConnect(Device,&r->Owner);if(!NT_SUCCESS(status))goto failed;
    status=r->Owner.Interface.RegisterRadio(r->Owner.Interface.Header.Context,f);
    if(!NT_SUCCESS(status))goto failed;
    r->Registered=TRUE;return STATUS_SUCCESS;
failed:
    RadioDrop(r);return status;
}
NTSTATUS RadioEnter(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous)
{
    CEN_RADIO_CORE *r=RadioGet(Device);CEN_RADIO_FUNCTION *f=&r->Function;USHORT command;
    UNREFERENCED_PARAMETER(Previous);
    if (!r->Registered || f->Bus.GetBusData(f->Bus.Context,PCI_WHICHSPACE_CONFIG,&command,4,2)!=2 ||
        (command&6)!=6) return STATUS_DEVICE_NOT_READY;
    for(ULONG i=0;i<f->Messages;i++) {
        WDF_INTERRUPT_INFO info;WDF_INTERRUPT_INFO_INIT(&info);WdfInterruptGetInfo(r->Interrupt[i],&info);
        if(!info.MessageSignaled) return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    r->Owner.Interface.RadioReady(r->Owner.Interface.Header.Context,f,TRUE);
    return STATUS_SUCCESS;
}
NTSTATUS RadioExit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target)
{
    CEN_RADIO_CORE *r=RadioGet(Device);UNREFERENCED_PARAMETER(Target);
    if(r->Registered)r->Owner.Interface.RadioReady(r->Owner.Interface.Header.Context,&r->Function,FALSE);
    CenTransportOffline(Device);
    return STATUS_SUCCESS;
}
NTSTATUS RadioRelease(WDFDEVICE Device,WDFCMRESLIST Resources)
{UNREFERENCED_PARAMETER(Resources);RadioDrop(RadioGet(Device));return STATUS_SUCCESS;}
BOOLEAN RadioInterrupt(WDFINTERRUPT Interrupt,ULONG Message)
{
    CEN_RADIO_CORE *r=RadioGet(WdfInterruptGetDevice(Interrupt));
    if(Message>=r->Function.Messages)return FALSE;
    InterlockedIncrement(&r->Function.Interrupts);
    InterlockedOr(&r->PendingMessages,(LONG)(1u<<Message));WdfInterruptQueueDpcForIsr(Interrupt);return TRUE;
}
VOID RadioDpc(WDFINTERRUPT Interrupt,WDFOBJECT Object)
{
    CEN_RADIO_CORE *r=RadioGet(WdfInterruptGetDevice(Interrupt));UNREFERENCED_PARAMETER(Object);
    PKEVENT event=(PKEVENT)InterlockedCompareExchangePointer((PVOID volatile *)&r->Function.BootEvent,NULL,NULL);
    ULONG pending=(ULONG)InterlockedExchange(&r->PendingMessages,0);
    if(event)KeSetEvent(event,IO_NO_INCREMENT,FALSE);
    if(pending)CenTransportInterrupt(r->Function.Device,pending);
}
NTSTATUS CenRadioAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init,ULONG Role)
{
    WDFDEVICE device;WDF_OBJECT_ATTRIBUTES attributes;WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    CEN_RADIO_CORE *r;NTSTATUS status;UNREFERENCED_PARAMETER(Driver);
    if(Role<1 || Role>2)return STATUS_INVALID_PARAMETER;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware=RadioPrepare;callbacks.EvtDeviceReleaseHardware=RadioRelease;
    callbacks.EvtDeviceD0EntryPostInterruptsEnabled=RadioEnter;callbacks.EvtDeviceD0ExitPreInterruptsDisabled=RadioExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init,&callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,CEN_RADIO_CORE);
    status=WdfDeviceCreate(&Init,&attributes,&device);if(!NT_SUCCESS(status))return status;
    r=RadioGet(device);r->Function.Device=device;r->Function.Role=Role;r->Function.Messages=Role==1?16:2;
    status=CenTransportCreate(device,&r->Function,&r->Owner);if(!NT_SUCCESS(status))return status;
    for(ULONG i=0;i<r->Function.Messages;i++) {
        WDF_INTERRUPT_CONFIG config;WDF_INTERRUPT_CONFIG_INIT(&config,RadioInterrupt,RadioDpc);
        config.AutomaticSerialization=FALSE;
        status=WdfInterruptCreate(device,&config,WDF_NO_OBJECT_ATTRIBUTES,&r->Interrupt[i]);
        if(!NT_SUCCESS(status))return status;
    }
    return STATUS_SUCCESS;
}
