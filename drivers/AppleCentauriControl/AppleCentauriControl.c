/* SPDX-License-Identifier: MIT */
/* Control-owner bring-up. ROM firmware is published only by an explicit
 * administrator IOCTL. Published buffers remain pinned until platform reset;
 * runtime reset/removal ownership and radio startup are subsequent stages. */
#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <wdmguid.h>
#include "ControlStatus.h"
#include "CentauriDma.h"
#include "CentauriOwner.h"
#include "CentauriFtab.h"

typedef struct _CEN_CONTROL {
    BUS_INTERFACE_STANDARD Bus;
    BOOLEAN BusHeld;
    DEVICE_RESET_INTERFACE_STANDARD Reset;
    BOOLEAN ResetHeld;
    PUCHAR Bar;
    SIZE_T BarLength;
    WDFINTERRUPT Interrupt[4];
    CEN_OWNER_LINK Owner;
    KEVENT RomEvent;
    CEN_CONTROL_STATUS Status;
} CEN_CONTROL;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CEN_CONTROL, ControlGet);
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ControlAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ControlPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE ControlRelease;
EVT_WDF_DEVICE_D0_ENTRY ControlEnter;
EVT_WDF_DEVICE_D0_EXIT ControlExit;
EVT_WDF_INTERRUPT_ISR ControlInterrupt;
EVT_WDF_INTERRUPT_DPC ControlInterruptDpc;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL ControlIoctl;

static VOID ControlUnmap(CEN_CONTROL *C)
{
    if (C->Bar) MmUnmapIoSpace(C->Bar, C->BarLength);
    C->Bar = NULL;
    C->BarLength = 0;
    if (C->ResetHeld) C->Reset.InterfaceDereference(C->Reset.Context);
    C->ResetHeld=FALSE;
    if (C->BusHeld) C->Bus.InterfaceDereference(C->Bus.Context);
    C->BusHeld = FALSE;
    CenOwnerUnbind(&C->Owner);
}

NTSTATUS ControlPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    CEN_CONTROL *c = ControlGet(Device);
    UCHAR config[64];
    ULONG index, count = WdfCmResourceListGetCount(Translated);
    NTSTATUS status;
    c->Status.Phase = 1;
    c->Status.MemoryResources = c->Status.InterruptResources = 0;
    status = WdfFdoQueryForInterface(Device, &GUID_BUS_INTERFACE_STANDARD,
        (PINTERFACE)&c->Bus, sizeof(c->Bus), 1, NULL);
    if (!NT_SUCCESS(status)) goto failed;
    c->BusHeld = TRUE;
    if (!c->Bus.GetBusData || !c->Bus.InterfaceDereference) {
        /* A valid bus interface must provide the reference pair. */
        c->BusHeld = c->Bus.InterfaceDereference != NULL;
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto failed;
    }
    if (c->Bus.GetBusData(c->Bus.Context, PCI_WHICHSPACE_CONFIG, config, 0,
                         sizeof(config)) != sizeof(config)) {
        status = STATUS_DEVICE_DATA_ERROR; goto failed;
    }
    RtlCopyMemory(&c->Status.PciIdentity, config, 4);
    RtlCopyMemory(&c->Status.PciCommand, config + 4, 2);
    RtlCopyMemory(&c->Status.Bar0, config + 0x10, 4);
    if (c->Status.PciIdentity != 0x1900106b && c->Status.PciIdentity != 0x1901106b) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto failed;
    }
    if (WdfCmResourceListGetCount(Raw) != count) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto failed;
    }
    for (index = 0; index < count; ++index) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR raw = WdfCmResourceListGetDescriptor(Raw, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR translated = WdfCmResourceListGetDescriptor(Translated, index);
        if (!raw || !translated) { status = STATUS_DEVICE_CONFIGURATION_ERROR; goto failed; }
        if (translated->Type == CmResourceTypeInterrupt) ++c->Status.InterruptResources;
        if (translated->Type != CmResourceTypeMemory) continue;
        ++c->Status.MemoryResources;
        if (raw->Type != CmResourceTypeMemory ||
            raw->u.Memory.Start.QuadPart != (c->Status.Bar0 & ~0xfu)) continue;
        c->Status.CpuBar0 = translated->u.Memory.Start.QuadPart;
        c->Status.Bar0Length = translated->u.Memory.Length;
        /* M5 CPU address translation must match the qualified Mu window.
         * Refuse an untranslated bus address before touching MMIO. */
        if (c->Bar || (c->Status.Bar0 & 1) ||
            c->Status.CpuBar0 < 0xb80000000ULL || c->Status.CpuBar0 >= 0xb84000000ULL ||
            c->Status.Bar0Length < 0x9080 ||
            c->Status.Bar0Length > 0xb84000000ULL - c->Status.CpuBar0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto failed;
        }
        c->BarLength = translated->u.Memory.Length;
        c->Bar = MmMapIoSpaceEx(translated->u.Memory.Start, c->BarLength,
                               PAGE_READWRITE | PAGE_NOCACHE);
        if (!c->Bar) { status = STATUS_INSUFFICIENT_RESOURCES; goto failed; }
    }
    if (!c->Bar || !c->Status.InterruptResources) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto failed;
    }
    status=CenOwnerBind(Device,&c->Owner);
    if (!NT_SUCCESS(status)) goto failed;
    c->Status.OwnerBindCount=c->Owner.Boot->BindCount;
    /* Version 1 ends at Reserved; newer WDK headers append v2/v3 fields.
     * Query and validate the requested ABI, not sizeof the newest structure.
     * This candidate only observes capabilities and never invokes a reset. */
    c->Status.ResetSupportedTypes=0;
    RtlZeroMemory(&c->Reset,sizeof(c->Reset));
    status=WdfFdoQueryForInterface(Device,&GUID_DEVICE_RESET_INTERFACE_STANDARD,
        (PINTERFACE)&c->Reset,(USHORT)RTL_SIZEOF_THROUGH_FIELD(DEVICE_RESET_INTERFACE_STANDARD,Reserved),
        DEVICE_RESET_INTERFACE_VERSION_1,NULL);
    c->Status.ResetQueryStatus=status;
    c->Status.ResetValidationStatus=status;
    c->Status.ResetSize=c->Reset.Size;c->Status.ResetVersion=c->Reset.Version;
    c->Status.ResetCallbacks=(c->Reset.InterfaceReference?1u:0u) |
        (c->Reset.InterfaceDereference?2u:0u) | (c->Reset.DeviceReset?4u:0u);
    if (NT_SUCCESS(status)) {
        c->ResetHeld=c->Reset.InterfaceDereference!=NULL;
        if (c->Reset.Size>=RTL_SIZEOF_THROUGH_FIELD(DEVICE_RESET_INTERFACE_STANDARD,Reserved) &&
            c->Reset.Version==DEVICE_RESET_INTERFACE_VERSION_1 && c->Reset.DeviceReset && c->ResetHeld)
            c->Status.ResetSupportedTypes=c->Reset.SupportedResetTypes;
        else c->Status.ResetValidationStatus=STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    c->Status.Phase = 2;
    c->Status.LastStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
failed:
    c->Status.LastStatus = status;
    ControlUnmap(c);
    return status;
}

NTSTATUS ControlEnter(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    CEN_CONTROL *c = ControlGet(Device);
    ULONG index;
    UNREFERENCED_PARAMETER(Previous);
    c->Status.ExecutionStage = READ_REGISTER_ULONG((PULONG)(c->Bar + 0x8000));
    c->Status.ImageResponse = READ_REGISTER_ULONG((PULONG)(c->Bar + 0x8040));
    for (index = 0; index < 4; ++index) {
        WDF_INTERRUPT_INFO info;
        WDF_INTERRUPT_INFO_INIT(&info);
        WdfInterruptGetInfo(c->Interrupt[index], &info);
        c->Status.Vector[index] = info.Vector;
        c->Status.MessageNumber[index] = info.MessageNumber;
        c->Status.MessageSignaled[index] = info.MessageSignaled;
        if (!info.MessageSignaled) {
            c->Status.LastStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (!c->Owner.Boot->Rom.Attempted && c->Status.ExecutionStage==0) c->Status.Phase=3;
    else if (c->Owner.Boot->Rom.Published && NT_SUCCESS(c->Owner.Boot->Rom.Status) &&
             (c->Status.ExecutionStage==4 || c->Status.ExecutionStage==1))
        c->Status.Phase=c->Status.ExecutionStage==4?4:5;
    else { c->Status.LastStatus=STATUS_INVALID_DEVICE_STATE;return STATUS_INVALID_DEVICE_STATE; }
    return STATUS_SUCCESS;
}

NTSTATUS ControlExit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    ControlGet(Device)->Status.Phase = 2;
    return STATUS_SUCCESS;
}

NTSTATUS ControlRelease(WDFDEVICE Device, WDFCMRESLIST Resources)
{
    CEN_CONTROL *c=ControlGet(Device);
    UNREFERENCED_PARAMETER(Resources);
    /* The ACPI owner keeps ROM/DART buffers across PCI personality changes. */
    ControlUnmap(c);c->Status.Phase=0;
    return STATUS_SUCCESS;
}

BOOLEAN ControlInterrupt(WDFINTERRUPT Interrupt, ULONG Message)
{
    CEN_CONTROL *c = ControlGet(WdfInterruptGetDevice(Interrupt));
    if (Message >= 4 || !c->Owner.Boot) return FALSE;
    InterlockedIncrement(&c->Status.InterruptCount[Message]);
    CenRomInterrupt(&c->Owner.Boot->Rom,c->Bar);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID ControlInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    CEN_CONTROL *c=ControlGet(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(Object);
    KeSetEvent(&c->RomEvent,IO_NO_INCREMENT,FALSE);
    if(c->Owner.Boot)KeSetEvent(&c->Owner.Boot->RadioEvent,IO_NO_INCREMENT,FALSE);
}

static VOID ControlDmaSnapshot(CEN_CONTROL *C)
{
    CEN_DART_STATS stats;
    if (C->Owner.Boot && C->Owner.Boot->Dart) {
        CenDartStatistics(C->Owner.Boot->Dart,&stats);
        C->Status.DmaBatches=stats.Batches;C->Status.DmaMaps=stats.Maps;
        C->Status.DmaUnmaps=stats.Unmaps;C->Status.DmaAllocations=stats.Allocations;
        C->Status.DmaLive=stats.LiveAllocations;C->Status.DmaPoisoned=stats.Poisoned;
        C->Status.DmaBatchStatus=stats.LastBatchStatus;
        C->Status.DmaBatchDone=stats.LastBatchDone;C->Status.DmaBatchCount=stats.LastBatchCount;
    }
}

static NTSTATUS ControlDmaProbe(CEN_CONTROL *C)
{
    static const SIZE_T lengths[3]={0x8000,0x2100000,0x4000};
    CEN_DMA buffers[3]={0}, reuse={0};
    NTSTATUS status=STATUS_SUCCESS, release;
    ++C->Status.DmaProbeCount;
    C->Status.DmaReusePassed=0;
    if (C->Status.Phase!=3 || C->Owner.Boot->Rom.Attempted || READ_REGISTER_ULONG((PULONG)(C->Bar+0x8000))!=0) {
        status=STATUS_INVALID_DEVICE_STATE;goto done;
    }
    if (!C->Owner.Boot->Dart) {
        status=CenDartCreate(&C->Owner.Boot->Dart);
        if (!NT_SUCCESS(status)) goto done;
    }
    for (ULONG i=0;i<3;i++) {
        status=CenDartAllocate(C->Owner.Boot->Dart,i+1,lengths[i],&buffers[i]);
        if (!NT_SUCCESS(status)) break;
        C->Status.DmaAddress[i]=buffers[i].DeviceAddress;
        C->Status.DmaIpa[i]=MmGetPhysicalAddress(buffers[i].Va).QuadPart;
        C->Status.DmaLength[i]=buffers[i].Length;
        if ((buffers[i].DeviceAddress&0x3fff) || buffers[i].DeviceAddress>=0x3fefc000 ||
            buffers[i].Length<lengths[i]) { status=STATUS_DEVICE_DATA_ERROR;break; }
    }
    for (ULONG i=3;i>0;i--) if (buffers[i-1].Token) {
        release=CenDartFreeUnpublished(C->Owner.Boot->Dart,&buffers[i-1]);
        if (!NT_SUCCESS(release)) status=release;
    }
    if (NT_SUCCESS(status)) {
        status=CenDartAllocate(C->Owner.Boot->Dart,1,lengths[0],&reuse);
        if (NT_SUCCESS(status)) {
            C->Status.DmaReusePassed=reuse.DeviceAddress==C->Status.DmaAddress[0];
            release=CenDartFreeUnpublished(C->Owner.Boot->Dart,&reuse);
            if (!NT_SUCCESS(release)) status=release;
            else if (!C->Status.DmaReusePassed) status=STATUS_DEVICE_DATA_ERROR;
        }
    }
done:
    C->Status.DmaStatus=status;
    ControlDmaSnapshot(C);
    return status;
}

static VOID ControlBootSnapshot(CEN_CONTROL *C)
{
    if (!C->Owner.Boot) return;
    C->Status.RomStatus=C->Owner.Boot->Rom.Status;C->Status.RomAttempted=C->Owner.Boot->Rom.Attempted;
    C->Status.RomPublished=C->Owner.Boot->Rom.Published;C->Status.RomStage=C->Owner.Boot->Rom.Stage;
    C->Status.RomResponse=C->Owner.Boot->Rom.Response;C->Status.RomWaits=C->Owner.Boot->Rom.Waits;
    C->Status.RomWakes=C->Owner.Boot->Rom.Wakes;C->Status.RomImageBytes=C->Owner.Boot->Rom.ImageBytes;
    C->Status.RomImageDma=C->Owner.Boot->Rom.Image.DeviceAddress;
    C->Status.RomDescriptorDma=C->Owner.Boot->Rom.Descriptor.DeviceAddress;
    C->Status.RomElapsed100ns=C->Owner.Boot->Rom.Elapsed100ns;
    if (C->Owner.Boot->Rom.Image.Va) C->Status.RomImageIpa=MmGetPhysicalAddress(C->Owner.Boot->Rom.Image.Va).QuadPart;
    if (C->Owner.Boot->Rom.Descriptor.Va) C->Status.RomDescriptorIpa=MmGetPhysicalAddress(C->Owner.Boot->Rom.Descriptor.Va).QuadPart;
    C->Status.RomTraceCount=0;
    for (ULONG i=0;i<16;i++) if (InterlockedCompareExchange(&C->Owner.Boot->Rom.Trace[i].Valid,0,0)) {
        ULONG out=C->Status.RomTraceCount++;
        C->Status.RomTrace[out][0]=C->Owner.Boot->Rom.Trace[i].Source;
        C->Status.RomTrace[out][1]=C->Owner.Boot->Rom.Trace[i].Response;
        C->Status.RomTrace[out][2]=C->Owner.Boot->Rom.Trace[i].Stage;
    }
    C->Owner.Interface.RadioSnapshot(C->Owner.Interface.Header.Context,C->Status.Radio);
    C->Status.RuntimeStatus=C->Owner.Boot->Runtime.Status;
    C->Status.RuntimePhase=C->Owner.Boot->Runtime.Phase;
    C->Status.RuntimeAttempted=C->Owner.Boot->Runtime.Attempted;
    C->Status.RuntimePublished=C->Owner.Boot->Runtime.Published;
    C->Status.RuntimeStage=C->Owner.Boot->Runtime.Stage;
    C->Status.RuntimeIpc=C->Owner.Boot->Runtime.Ipc;
    C->Status.RuntimeWaits=C->Owner.Boot->Runtime.Waits;
    C->Status.RuntimeWakes=C->Owner.Boot->Runtime.Wakes;
    C->Status.RuntimeElapsed100ns=C->Owner.Boot->Runtime.Elapsed100ns;
    C->Status.SecondaryDma=C->Owner.Boot->Runtime.Secondary.DeviceAddress;
    C->Status.SecondaryBytes=C->Owner.Boot->Runtime.SecondaryBytes;
    C->Status.ContextDma=C->Owner.Boot->Runtime.Context.DeviceAddress;
    C->Status.CchiMainHead=C->Owner.Boot->Runtime.MainHead;
    C->Status.CchiTail=C->Owner.Boot->Runtime.CchiTail;
    C->Status.AlphaStage=C->Owner.Boot->Runtime.AlphaStage;
    C->Status.BetaStage=C->Owner.Boot->Runtime.BetaStage;
    for(ULONG i=0;i<3;i++) {
        C->Status.WorkingBytes[i]=C->Owner.Boot->Runtime.WorkingBytes[i];
        C->Status.WorkingDma[i]=C->Owner.Boot->Runtime.Working[i].DeviceAddress;
    }
    ControlDmaSnapshot(C);
    CenDartResetSnapshot(C->Owner.Boot->Dart,C->Status.ResetBackend,&C->Status.ResetCleanup);
    C->Status.ResetRequestState=(ULONG)InterlockedCompareExchange(&C->Owner.Boot->ResetRequestState,0,0);
    C->Status.ResetRequestStatus=C->Owner.Boot->ResetRequestStatus;
}

static NTSTATUS ControlRomBoot(CEN_CONTROL *C)
{
    NTSTATUS status=STATUS_INVALID_DEVICE_STATE;
    if (C->Status.Phase!=3 || C->Owner.Boot->Rom.Attempted) return status;
    if (!C->Owner.Boot->Dart) {
        status=CenDartCreate(&C->Owner.Boot->Dart);
        if (!NT_SUCCESS(status)) { C->Owner.Boot->Rom.Status=status;C->Status.RomStatus=status;return status; }
    }
    status=CenRomBoot(&C->Owner.Boot->Rom,C->Owner.Boot->Dart,C->Bar,&C->Bus,&C->RomEvent);
    ControlBootSnapshot(C);
    C->Status.ExecutionStage=C->Owner.Boot->Rom.Stage;C->Status.ImageResponse=C->Owner.Boot->Rom.Response;
    ControlDmaSnapshot(C);
    if (NT_SUCCESS(status)) C->Status.Phase=4; /* preboot; radios not started */
    return status;
}

VOID ControlIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t Out, size_t In, ULONG Code)
{
    CEN_CONTROL_STATUS *output;
    NTSTATUS status;
    CEN_CONTROL *c = ControlGet(WdfIoQueueGetDevice(Queue));
    UNREFERENCED_PARAMETER(Out);
    UNREFERENCED_PARAMETER(In);
    if(Code==IOCTL_CEN_CONTROL_CRASH_INFO) {
        CEN_CRASH_INFO *info=NULL;
        status=WdfRequestRetrieveOutputBuffer(Request,sizeof(*info),(PVOID *)&info,NULL);
        if(NT_SUCCESS(status)) {
            RtlZeroMemory(info,sizeof(*info));status=STATUS_DEVICE_NOT_READY;
            if(c->Owner.Boot)status=c->Owner.Interface.LockRuntime(c->Owner.Interface.Header.Context,c->Owner.Boot);
            if(NT_SUCCESS(status)) {
                CEN_RUNTIME *runtime=&c->Owner.Boot->Runtime;
                status=STATUS_DEVICE_NOT_READY;
                if(runtime->Published && runtime->Secondary.Va) {
                    status=CenFtabFind(runtime->Secondary.Va,runtime->SecondaryBytes,"cras",&info->Offset,&info->Length);
                    if(NT_SUCCESS(status)) {
                        info->Size=sizeof(*info);info->Version=1;info->SecondaryBytes=runtime->SecondaryBytes;
                        info->SecondaryIpa=MmGetPhysicalAddress(runtime->Secondary.Va).QuadPart;
                    }
                }
                c->Owner.Interface.UnlockRuntime(c->Owner.Interface.Header.Context);
            }
        }
        WdfRequestCompleteWithInformation(Request,status,NT_SUCCESS(status)?sizeof(*info):0);return;
    }
    if(Code==IOCTL_CEN_CONTROL_EXPOSE_RADIOS) {
        status=STATUS_DEVICE_NOT_READY;
        if(c->Owner.Boot)status=c->Owner.Interface.ExposeRadios(c->Owner.Interface.Header.Context,
            c->Owner.Boot,&c->Status.ExposedRadios);
        c->Status.ExposeStatus=status;WdfRequestComplete(Request,status);return;
    }
    if (Code == IOCTL_CEN_CONTROL_RUNTIME_BOOT) {
        status=STATUS_INVALID_DEVICE_STATE;
        if(c->Status.Phase==5 && c->Owner.Boot) {
            status=c->Owner.Interface.LockRuntime(c->Owner.Interface.Header.Context,c->Owner.Boot);
            if(NT_SUCCESS(status)) {
                status=CenRuntimeBoot(&c->Owner.Boot->Runtime,c->Owner.Boot->Dart,
                    &c->Owner.Boot->Rom,c->Bar,&c->Bus,&c->Owner.Boot->RadioEvent,c->Owner.Boot->Radio);
                c->Owner.Interface.UnlockRuntime(c->Owner.Interface.Header.Context);
            }
        }
        ControlBootSnapshot(c);
        WdfRequestComplete(Request,status);return;
    }
    if (Code == IOCTL_CEN_CONTROL_RESET_REQUEST) {
        status=STATUS_INVALID_DEVICE_STATE;
        if (c->Status.Phase==4 && c->Owner.Boot && c->ResetHeld &&
            NT_SUCCESS(c->Status.ResetValidationStatus)) {
            CenDartResetSnapshot(c->Owner.Boot->Dart,c->Status.ResetBackend,&c->Status.ResetCleanup);
            if (!c->Status.ResetBackend[0] && c->Status.ResetBackend[3]==1)
                status=c->Owner.Interface.RequestReset(c->Owner.Interface.Header.Context,
                    c->Owner.Boot,&c->Reset);
        }
        WdfRequestComplete(Request,status);return;
    }
    if (Code == IOCTL_CEN_CONTROL_RESET_ARM) {
        status=STATUS_INVALID_DEVICE_STATE;
        if (c->Status.Phase==4 && c->Owner.Boot && c->Owner.Boot->Rom.Published)
            status=CenDartArmReset(c->Owner.Boot->Dart,c->Status.ResetBackend);
        c->Status.ResetArmStatus=status;WdfRequestComplete(Request,status);return;
    }
    if (Code == IOCTL_CEN_CONTROL_ROM_BOOT) {
        WdfRequestComplete(Request,ControlRomBoot(c));return;
    }
    if (Code == IOCTL_CEN_CONTROL_DMA_PROBE) {
        WdfRequestComplete(Request,ControlDmaProbe(c));return;
    }
    if (Code != IOCTL_CEN_CONTROL_STATUS) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST); return;
    }
    ControlBootSnapshot(c);
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*output), (PVOID *)&output, NULL);
    if (NT_SUCCESS(status)) RtlCopyMemory(output, &c->Status, sizeof(*output));
    WdfRequestCompleteWithInformation(Request, status, NT_SUCCESS(status) ? sizeof(*output) : 0);
}

NTSTATUS ControlAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    DECLARE_CONST_UNICODE_STRING(name, L"\\Device\\AppleCentauriControl");
    DECLARE_CONST_UNICODE_STRING(link, L"\\DosDevices\\AppleCentauriControl");
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queue;
    CEN_CONTROL *c;
    NTSTATUS status;
    ULONG index,role;
    if (CenOwnerIsPlatform(Init)) return CenOwnerAdd(Driver,Init);
    role=CenRadioRole(Init);
    if(role)return CenRadioAdd(Driver,Init,role);
    status = WdfDeviceInitAssignName(Init, &name);
    if (!NT_SUCCESS(status)) return status;
    status = WdfDeviceInitAssignSDDLString(Init, &sddl);
    if (!NT_SUCCESS(status)) return status;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = ControlPrepare;
    callbacks.EvtDeviceReleaseHardware = ControlRelease;
    callbacks.EvtDeviceD0Entry = ControlEnter;
    callbacks.EvtDeviceD0Exit = ControlExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CEN_CONTROL);
    status = WdfDeviceCreate(&Init, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;
    c = ControlGet(device);
    c->Status.Size = sizeof(c->Status);
    c->Status.Version = CEN_CONTROL_STATUS_VERSION;
    KeInitializeEvent(&c->RomEvent,NotificationEvent,FALSE);
    for (index = 0; index < 4; ++index) {
        WDF_INTERRUPT_CONFIG config;
        WDF_INTERRUPT_CONFIG_INIT(&config, ControlInterrupt, ControlInterruptDpc);
        config.AutomaticSerialization = FALSE;
        status = WdfInterruptCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, &c->Interrupt[index]);
        if (!NT_SUCCESS(status)) return status;
    }
    status = WdfDeviceCreateSymbolicLink(device, &link);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.EvtIoDeviceControl = ControlIoctl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfIoQueueCreate(device, &queue, &attributes, WDF_NO_HANDLE);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, ControlAdd);
    return WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
