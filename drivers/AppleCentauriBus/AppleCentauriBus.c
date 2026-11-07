/* SPDX-License-Identifier: MIT */
/* Exclusive ACPI N1 bus owner. Firmware requirements: ../AppleCentauriCommon/BUS.md. */
#include "../AppleCentauriCommon/CentauriPlatformWdf.h"
#include "../AppleCentauriCommon/CentauriPcieCore.h"
#include <bcrypt.h>

static const GUID BusGuid={0x496b8280,0x6f25,0x11d0,{0xbe,0xaf,0x08,0,0x2b,0xe2,9,0x2f}};
static const GUID PlatformGuid={0xcf29579d,0x3b50,0x4662,{0xa4,0xb1,0xc2,0x76,0x0c,0xe8,0x22,0x61}};
static const UINT64 Bases[]={0x1cb0000000,0x488000000,0x488028000,0x48f010000,0x39a000300,0xb80000000};
static const ULONG Sizes[]={0x200000,0x20000,0x4000,0x1000,4,0x600000};
typedef struct _BUS_CONTEXT {
    WDFDEVICE Device,Children[2]; WDFWAITLOCK Lock;
    CEN_PLATFORM_PROVIDER Provider; struct cen_pcie Pcie;
    PUCHAR Mapped[5],Bars[3]; SIZE_T BarLengths[3];
    PUCHAR Firmware; ULONG FirmwareLength; UCHAR FirmwareHash[32];
    BOOLEAN InitialDrain,Closing,ResourcesHeld;
    volatile LONG ConfigReferences;
} BUS_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BUS_CONTEXT,BusContext)
typedef struct _CHILD_CONTEXT {
    BUS_CONTEXT *Bus;WDFDEVICE Device;ULONG Function;
    CEN_PLATFORM_INTERFACE Platform;BUS_INTERFACE_STANDARD Config;
    UCHAR Identity[PCI_COMMON_HDR_LENGTH];
} CHILD_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHILD_CONTEXT,ChildContext)
typedef struct _ALLOCATION {PVOID Base;} ALLOCATION;
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BusAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BusPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BusRelease;
EVT_WDF_DEVICE_D0_ENTRY BusD0Entry;
EVT_WDF_DEVICE_D0_EXIT BusD0Exit;
EVT_WDF_DEVICE_RESOURCES_QUERY ChildResources;
EVT_WDF_DEVICE_RESOURCE_REQUIREMENTS_QUERY ChildRequirements;
EVT_WDF_DEVICE_PROCESS_QUERY_INTERFACE_REQUEST ChildQuery;

static VOID DelayUs(void *Context,unsigned Us) {
    LARGE_INTEGER interval;UNREFERENCED_PARAMETER(Context);
    if(Us<50){KeStallExecutionProcessor(Us);return;}
    interval.QuadPart=-(LONGLONG)Us*10;KeDelayExecutionThread(KernelMode,FALSE,&interval);
}
static PUCHAR Register(BUS_CONTEXT *b,enum cen_pcie_space Space,unsigned Function,ULONG Offset,unsigned Width) {
    ULONG index;SIZE_T delta=Offset;
    if((Width!=2 && Width!=4) || (Offset&(Width-1)))return NULL;
    switch(Space) {
    case CEN_ECAM:
        if(Function>3 || Offset>0x1000-Width)return NULL;
        index=0;delta+=(Function==3?0:0x100000+Function*0x1000);break;
    case CEN_PORT:index=2;break;
    case CEN_PHY:index=3;break;
    case CEN_PAD:index=4;break;
    default:return NULL;
    }
    return b->Mapped[index] && delta<=Sizes[index]-Width?b->Mapped[index]+delta:NULL;
}
static int ReadPcie(void *Context,enum cen_pcie_space Space,unsigned Function,uint32_t Offset,unsigned Width,uint32_t *Value) {
    PUCHAR r=Register(Context,Space,Function,Offset,Width);if(!r)return -1;
    *Value=Width==2?READ_REGISTER_USHORT((PUSHORT)r):READ_REGISTER_ULONG((PULONG)r);return 0;
}
static int WritePcie(void *Context,enum cen_pcie_space Space,unsigned Function,uint32_t Offset,unsigned Width,uint32_t Value) {
    PUCHAR r=Register(Context,Space,Function,Offset,Width);if(!r)return -1;
    if(Width==2)WRITE_REGISTER_USHORT((PUSHORT)r,(USHORT)Value);else WRITE_REGISTER_ULONG((PULONG)r,Value);
    KeMemoryBarrier();return 0;
}
static int ReadCore(void *Context,enum cen_space Space,unsigned Function,uint32_t Offset,uint32_t *Value) {
    BUS_CONTEXT *b=Context;PUCHAR r;
    if(Space==CEN_PCI)return ReadPcie(b,CEN_ECAM,Function,Offset,4,Value);
    if(Offset&3)return -1;
    if(Space==CEN_DART) {if(Offset>Sizes[1]-4 || !b->Mapped[1])return -1;r=b->Mapped[1]+Offset;}
    else {if(Function>2 || !b->Bars[Function] || Offset>b->BarLengths[Function]-4)return -1;r=b->Bars[Function]+Offset;}
    *Value=READ_REGISTER_ULONG((PULONG)r);return 0;
}
static int WriteCore(void *Context,enum cen_space Space,unsigned Function,uint32_t Offset,uint32_t Value) {
    BUS_CONTEXT *b=Context;PUCHAR r;
    if(Space==CEN_PCI)return WritePcie(b,CEN_ECAM,Function,Offset,4,Value);
    if(Offset&3)return -1;
    if(Space==CEN_DART) {if(Offset>Sizes[1]-4 || !b->Mapped[1])return -1;r=b->Mapped[1]+Offset;}
    else {if(Function>2 || !b->Bars[Function] || Offset>b->BarLengths[Function]-4)return -1;r=b->Bars[Function]+Offset;}
    WRITE_REGISTER_ULONG((PULONG)r,Value);KeMemoryBarrier();return 0;
}
static int Barrier(void *Context){UNREFERENCED_PARAMETER(Context);KeMemoryBarrier();return 0;}
static void DelayMs(void *Context,unsigned Ms){DelayUs(Context,Ms*1000);}
static int Allocate(void *Context,size_t Bytes,struct cen_memory *Memory) {
    PHYSICAL_ADDRESS low={0},high,boundary={0},pa;ALLOCATION *a;unsigned attempt;
    UNREFERENCED_PARAMETER(Context);high.QuadPart=(1LL<<42)-1;
    if(!Bytes || Bytes>64*1024*1024 || (Bytes&0x3fff))return -1;
    a=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*a),CEN_TAG);if(!a)return -1;
    for(attempt=0;attempt<8;attempt++) {
        SIZE_T offset;ULONG_PTR va;
        a->Base=MmAllocateContiguousMemorySpecifyCacheNode(Bytes+0x4000,low,high,boundary,MmNonCached,MM_ANY_NODE_OK);
        if(!a->Base)break;pa=MmGetPhysicalAddress(a->Base);va=(ULONG_PTR)a->Base;
        offset=(SIZE_T)(-(UINT64)pa.QuadPart)&0x3fff;
        if(!((va+offset)&0x3fff)) {
            Memory->va=(PUCHAR)a->Base+offset;Memory->pa=pa.QuadPart+offset;Memory->size=Bytes;Memory->token=a;return 0;
        }
        MmFreeContiguousMemory(a->Base);a->Base=NULL;
    }
    ExFreePoolWithTag(a,CEN_TAG);return -1;
}
static void Free(void *Context,struct cen_memory *Memory) {
    ALLOCATION *a=Memory->token;UNREFERENCED_PARAMETER(Context);
    MmFreeContiguousMemory(a->Base);ExFreePoolWithTag(a,CEN_TAG);
}
static int MapBar(BUS_CONTEXT *b,unsigned Function) {
    PHYSICAL_ADDRESS pa;SIZE_T length=b->Pcie.bar_size[Function];
    if(length<0x4000 || length>0x200000)return -1;
    if(b->Bars[Function]) {
        if(b->BarLengths[Function]==length)return 0;
        if(b->Children[0] || b->Children[1])return -1;
        MmUnmapIoSpace(b->Bars[Function],b->BarLengths[Function]);b->Bars[Function]=NULL;
    }
    pa.QuadPart=Bases[5]+Function*0x200000;
    b->Bars[Function]=MmMapIoSpaceEx(pa,length,PAGE_READWRITE|PAGE_NOCACHE);
    if(!b->Bars[Function])return -1;b->BarLengths[Function]=length;return 0;
}
static int PrepareRadio(void *Context,unsigned Function,uint64_t Msi) {
    BUS_CONTEXT *b=Context;if(cen_pcie_prepare(&b->Pcie,Function,Msi))return -1;return MapBar(b,Function);
}
static int Cycle(void *Context){return cen_pcie_cycle(&((BUS_CONTEXT *)Context)->Pcie);}
static int Quiet(void *Context,int Function) {
    BUS_CONTEXT *b=Context;
    /* The first drain also returns the cold endpoint to ROM with BME clear. */
    if(Function<0 && !b->InitialDrain) {
        if(cen_pcie_cycle(&b->Pcie))return -1;b->InitialDrain=TRUE;return 0;
    }
    return cen_pcie_quiet(&b->Pcie,Function);
}
static int Authenticate(void *Context,const void *Firmware,size_t Length) {
    BUS_CONTEXT *b=Context;BCRYPT_ALG_HANDLE alg=NULL;UCHAR digest[32];NTSTATUS status;
    if(Firmware!=b->Firmware || Length!=b->FirmwareLength)return -1;
    status=BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,NULL,0);
    if(NT_SUCCESS(status))status=BCryptHash(alg,NULL,0,(PUCHAR)Firmware,(ULONG)Length,digest,sizeof(digest));
    if(alg)BCryptCloseAlgorithmProvider(alg,0);
    return NT_SUCCESS(status) && RtlCompareMemory(digest,b->FirmwareHash,32)==32?0:-1;
}
static NTSTATUS LoadFirmware(BUS_CONTEXT *b) {
    DECLARE_CONST_UNICODE_STRING(name,L"FirmwareSha256");
    DECLARE_CONST_UNICODE_STRING(path,L"\\SystemRoot\\System32\\drivers\\AppleN1-25G76.ftab");
    WDFKEY key;ULONG length=0,type=0;OBJECT_ATTRIBUTES attributes;HANDLE file=NULL;
    IO_STATUS_BLOCK io;FILE_STANDARD_INFORMATION info;NTSTATUS status;
    status=WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key);
    if(!NT_SUCCESS(status))return status;
    status=WdfRegistryQueryValue(key,&name,sizeof(b->FirmwareHash),b->FirmwareHash,&length,&type);WdfRegistryClose(key);
    if(!NT_SUCCESS(status) || type!=REG_BINARY || length!=32)return STATUS_INVALID_IMAGE_HASH;
    InitializeObjectAttributes(&attributes,(PUNICODE_STRING)&path,OBJ_KERNEL_HANDLE|OBJ_CASE_INSENSITIVE,NULL,NULL);
    status=ZwCreateFile(&file,FILE_READ_DATA|SYNCHRONIZE,&attributes,&io,NULL,FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ,
        FILE_OPEN,FILE_NON_DIRECTORY_FILE|FILE_SYNCHRONOUS_IO_NONALERT,NULL,0);
    if(!NT_SUCCESS(status))return status;
    status=ZwQueryInformationFile(file,&io,&info,sizeof(info),FileStandardInformation);
    if(NT_SUCCESS(status) && (info.EndOfFile.QuadPart<0x30 || info.EndOfFile.QuadPart>64*1024*1024))status=STATUS_INVALID_IMAGE_FORMAT;
    if(NT_SUCCESS(status)) {
        b->FirmwareLength=(ULONG)info.EndOfFile.QuadPart;
        b->Firmware=ExAllocatePool2(POOL_FLAG_NON_PAGED,b->FirmwareLength,CEN_TAG);
        if(!b->Firmware)status=STATUS_INSUFFICIENT_RESOURCES;
        else {status=ZwReadFile(file,NULL,NULL,NULL,&io,b->Firmware,b->FirmwareLength,NULL,NULL);
            if(NT_SUCCESS(status) && io.Information!=b->FirmwareLength)status=STATUS_END_OF_FILE;}
    }
    ZwClose(file);if(NT_SUCCESS(status) && Authenticate(b,b->Firmware,b->FirmwareLength))status=STATUS_INVALID_IMAGE_HASH;
    return status;
}
static VOID ConfigReference(PVOID Context) {
    CHILD_CONTEXT *c=Context;
    WdfObjectReference(c->Device);WdfObjectReference(c->Bus->Device);
    InterlockedIncrement(&c->Bus->ConfigReferences);
}
static VOID ConfigDereference(PVOID Context) {
    CHILD_CONTEXT *c=Context;WDFDEVICE child=c->Device,parent=c->Bus->Device;
    InterlockedDecrement(&c->Bus->ConfigReferences);
    WdfObjectDereference(parent);WdfObjectDereference(child);
}
static ULONG ConfigRead(PVOID Context,ULONG Which,PVOID Buffer,ULONG Offset,ULONG Length) {
    CHILD_CONTEXT *c=Context;
    if(Which!=PCI_WHICHSPACE_CONFIG || !Buffer || Offset>sizeof(c->Identity) || Length>sizeof(c->Identity)-Offset)return 0;
    /* This is the immutable identity/header interface used by CenPrepare.
     * Never access ECAM from a consumer during reset, power-down or removal. */
    RtlCopyMemory(Buffer,c->Identity+Offset,Length);
    return Length;
}
static ULONG ConfigWrite(PVOID Context,ULONG Which,PVOID Buffer,ULONG Offset,ULONG Length) {
    UNREFERENCED_PARAMETER(Context);UNREFERENCED_PARAMETER(Which);UNREFERENCED_PARAMETER(Buffer);
    UNREFERENCED_PARAMETER(Offset);UNREFERENCED_PARAMETER(Length);return 0;
}
NTSTATUS ChildQuery(WDFDEVICE Device,LPGUID Guid,PINTERFACE Interface,PVOID Data) {
    CHILD_CONTEXT *c=ChildContext(Device);UNREFERENCED_PARAMETER(Guid);UNREFERENCED_PARAMETER(Interface);UNREFERENCED_PARAMETER(Data);
    return c->Bus->Closing?STATUS_DELETE_PENDING:STATUS_SUCCESS;
}
NTSTATUS ChildResources(WDFDEVICE Device,WDFCMRESLIST Resources) {
    CHILD_CONTEXT *c=ChildContext(Device);CM_PARTIAL_RESOURCE_DESCRIPTOR r={0};
    r.Type=CmResourceTypeMemory;r.ShareDisposition=CmResourceShareDeviceExclusive;r.Flags=CM_RESOURCE_MEMORY_READ_WRITE;
    r.u.Memory.Start.QuadPart=Bases[5]+c->Function*0x200000;r.u.Memory.Length=(ULONG)c->Bus->BarLengths[c->Function];
    return WdfCmResourceListAppendDescriptor(Resources,&r);
}
NTSTATUS ChildRequirements(WDFDEVICE Device,WDFIORESREQLIST Requirements) {
    CHILD_CONTEXT *c=ChildContext(Device);IO_RESOURCE_DESCRIPTOR r={0};WDFIORESLIST list;NTSTATUS status;
    status=WdfIoResourceListCreate(Requirements,WDF_NO_OBJECT_ATTRIBUTES,&list);if(!NT_SUCCESS(status))return status;
    r.Type=CmResourceTypeMemory;r.ShareDisposition=CmResourceShareDeviceExclusive;r.Flags=CM_RESOURCE_MEMORY_READ_WRITE;
    r.u.Memory.MinimumAddress.QuadPart=Bases[5]+c->Function*0x200000;
    r.u.Memory.Length=(ULONG)c->Bus->BarLengths[c->Function];r.u.Memory.Alignment=0x1000;
    r.u.Memory.MaximumAddress.QuadPart=r.u.Memory.MinimumAddress.QuadPart+r.u.Memory.Length-1;
    status=WdfIoResourceListAppendDescriptor(list,&r);if(NT_SUCCESS(status))status=WdfIoResourceRequirementsListAppendIoResList(Requirements,list);
    return status;
}
static NTSTATUS MakeChildren(BUS_CONTEXT *b) {
    unsigned i;NTSTATUS status;WDF_QUERY_INTERFACE_CONFIG query;
    for(i=0;i<2;i++) {
        PWDFDEVICE_INIT init=WdfPdoInitAllocate(b->Device);WDF_OBJECT_ATTRIBUTES a;WDF_PDO_EVENT_CALLBACKS callbacks;
        UNICODE_STRING id,instance;CHILD_CONTEXT *c;
        if(!init)return STATUS_INSUFFICIENT_RESOURCES;
        RtlInitUnicodeString(&id,i?L"AURORA\\N1BETA":L"AURORA\\N1ALPHA");RtlInitUnicodeString(&instance,i?L"2":L"1");
        status=WdfPdoInitAssignDeviceID(init,&id);if(NT_SUCCESS(status))status=WdfPdoInitAddHardwareID(init,&id);
        if(NT_SUCCESS(status))status=WdfPdoInitAssignInstanceID(init,&instance);
        if(!NT_SUCCESS(status)){WdfDeviceInitFree(init);return status;}
        WDF_PDO_EVENT_CALLBACKS_INIT(&callbacks);callbacks.EvtDeviceResourcesQuery=ChildResources;
        callbacks.EvtDeviceResourceRequirementsQuery=ChildRequirements;WdfPdoInitSetEventCallbacks(init,&callbacks);
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,CHILD_CONTEXT);a.ExecutionLevel=WdfExecutionLevelPassive;
        status=WdfDeviceCreate(&init,&a,&b->Children[i]);if(!NT_SUCCESS(status)){if(init)WdfDeviceInitFree(init);return status;}
        c=ChildContext(b->Children[i]);c->Bus=b;c->Device=b->Children[i];c->Function=i+1;
        READ_REGISTER_BUFFER_UCHAR(b->Mapped[0]+0x100000+c->Function*0x1000,c->Identity,sizeof(c->Identity));
        status=CenPlatformProviderBindRadio(&b->Provider,i+1,WdfDeviceWdmGetDeviceObject(b->Children[i]));if(!NT_SUCCESS(status))return status;
    }
    for(i=0;i<2;i++) {
        CHILD_CONTEXT *c=ChildContext(b->Children[i]);
        status=CenPlatformProviderDescribe(&b->Provider,&c->Platform);if(!NT_SUCCESS(status))return status;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&c->Platform,&PlatformGuid,ChildQuery);
        status=WdfDeviceAddQueryInterface(b->Children[i],&query);if(!NT_SUCCESS(status))return status;
        c->Config.Size=sizeof(c->Config);c->Config.Version=1;c->Config.Context=c;c->Config.InterfaceReference=ConfigReference;
        c->Config.InterfaceDereference=ConfigDereference;c->Config.GetBusData=ConfigRead;c->Config.SetBusData=ConfigWrite;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&c->Config,&BusGuid,ChildQuery);
        status=WdfDeviceAddQueryInterface(b->Children[i],&query);if(!NT_SUCCESS(status))return status;
    }
    for(i=0;i<2;i++){status=WdfFdoAddStaticChild(b->Device,b->Children[i]);if(!NT_SUCCESS(status))return status;}
    return STATUS_SUCCESS;
}
static VOID Unmap(BUS_CONTEXT *b) {
    unsigned i;
    for(i=0;i<3;i++)if(b->Bars[i]){MmUnmapIoSpace(b->Bars[i],b->BarLengths[i]);b->Bars[i]=NULL;}
    for(i=0;i<5;i++)if(b->Mapped[i]){MmUnmapIoSpace(b->Mapped[i],Sizes[i]);b->Mapped[i]=NULL;}
    if(b->Firmware){ExFreePoolWithTag(b->Firmware,CEN_TAG);b->Firmware=NULL;}b->ResourcesHeld=FALSE;
}
NTSTATUS BusPrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Translated) {
    BUS_CONTEXT *b=BusContext(Device);ULONG i,j,count,seen=0;NTSTATUS status;
    struct cen_pcie_io io={b,ReadPcie,WritePcie,DelayUs};
    struct cen_host host={b,Allocate,Free,ReadCore,WriteCore,Barrier,DelayMs,Quiet,PrepareRadio,Cycle,Authenticate};
    const struct cen_config config={0x8142,0x24,CEN_CORE_PROFILE,{0x100,0x101,0x102},0,0x20000000};
    if(b->ResourcesHeld || b->Closing)return STATUS_INVALID_DEVICE_STATE;
    count=WdfCmResourceListGetCount(Translated);
    if(count<6 || count>24 || WdfCmResourceListGetCount(Raw)!=count)return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(i=0;i<count;i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR raw=WdfCmResourceListGetDescriptor(Raw,i),r=WdfCmResourceListGetDescriptor(Translated,i);
        if(!raw || !r || raw->Type!=r->Type)return STATUS_DEVICE_CONFIGURATION_ERROR;
        /* ACPI private metadata is opaque, not another owned address range. */
        if(r->Type==CmResourceTypeDevicePrivate)continue;
        if(r->Type!=CmResourceTypeMemory ||
           raw->u.Memory.Start.QuadPart!=r->u.Memory.Start.QuadPart || raw->u.Memory.Length!=r->u.Memory.Length ||
           raw->Flags!=CM_RESOURCE_MEMORY_READ_WRITE || r->Flags!=CM_RESOURCE_MEMORY_READ_WRITE ||
           raw->ShareDisposition!=CmResourceShareDeviceExclusive ||
           r->ShareDisposition!=CmResourceShareDeviceExclusive)return STATUS_DEVICE_CONFIGURATION_ERROR;
        for(j=0;j<6;j++)if((UINT64)r->u.Memory.Start.QuadPart==Bases[j] && r->u.Memory.Length==Sizes[j])break;
        if(j==6 || (seen&(1u<<j)))return STATUS_DEVICE_CONFIGURATION_ERROR;seen|=1u<<j;
    }
    if(seen!=0x3f)return STATUS_DEVICE_CONFIGURATION_ERROR;
    status=LoadFirmware(b);if(!NT_SUCCESS(status)){Unmap(b);return status;}
    for(i=0;i<5;i++) {PHYSICAL_ADDRESS pa;pa.QuadPart=Bases[i];b->Mapped[i]=MmMapIoSpaceEx(pa,Sizes[i],PAGE_READWRITE|PAGE_NOCACHE);
        if(!b->Mapped[i]){Unmap(b);return STATUS_INSUFFICIENT_RESOURCES;}}
    b->ResourcesHeld=TRUE;
    /* Pin all transport resources before the first hardware mutation. */
    WdfObjectReference(Device);
    if(cen_pcie_init(&b->Pcie,&io) || MapBar(b,0))return STATUS_DEVICE_HARDWARE_ERROR;
    {uint32_t stage;if(ReadCore(b,CEN_BAR,0,0x8000,&stage) || stage!=0)return STATUS_DEVICE_NOT_READY;}
    status=CenPlatformProviderInitialize(&b->Provider,Device,b->Lock,&host,&config);
    if(NT_SUCCESS(status))status=CenPlatformProviderBoot(&b->Provider,b->Firmware,b->FirmwareLength);
    if(NT_SUCCESS(status))status=MakeChildren(b);
    return status;
}
NTSTATUS BusRelease(WDFDEVICE Device,WDFCMRESLIST Resources) {
    BUS_CONTEXT *b=BusContext(Device);NTSTATUS status;UNREFERENCED_PARAMETER(Resources);b->Closing=TRUE;
    if(!b->ResourcesHeld){Unmap(b);return STATUS_SUCCESS;}
    if(InterlockedCompareExchange(&b->ConfigReferences,0,0))return STATUS_DEVICE_BUSY;
    if(!b->Provider.OwnerHeld) {
        if(cen_pcie_quiet(&b->Pcie,-1))return STATUS_DEVICE_HARDWARE_ERROR;
    } else {
        status=CenPlatformProviderStop(&b->Provider);if(!NT_SUCCESS(status))return status;
    }
    Unmap(b);WdfObjectDereference(Device);return STATUS_SUCCESS;
}
NTSTATUS BusD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    BUS_CONTEXT *b=BusContext(Device);UNREFERENCED_PARAMETER(Previous);
    return !b->Closing && b->Provider.Core.phase==CEN_READY?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
NTSTATUS BusD0Exit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    BUS_CONTEXT *b=BusContext(Device);
    if(Target!=WdfPowerDeviceD3Final){b->Closing=TRUE;return STATUS_DEVICE_POWER_FAILURE;}
    return STATUS_SUCCESS;
}
NTSTATUS BusAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
    WDF_OBJECT_ATTRIBUTES a;WDF_PNPPOWER_EVENT_CALLBACKS pnp;WDFDEVICE device;BUS_CONTEXT *b;NTSTATUS status;
    UNREFERENCED_PARAMETER(Driver);WdfDeviceInitSetDeviceType(Init,FILE_DEVICE_BUS_EXTENDER);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);pnp.EvtDevicePrepareHardware=BusPrepare;pnp.EvtDeviceReleaseHardware=BusRelease;
    pnp.EvtDeviceD0Entry=BusD0Entry;pnp.EvtDeviceD0Exit=BusD0Exit;WdfDeviceInitSetPnpPowerEventCallbacks(Init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,BUS_CONTEXT);a.ExecutionLevel=WdfExecutionLevelPassive;
    status=WdfDeviceCreate(&Init,&a,&device);if(!NT_SUCCESS(status))return status;b=BusContext(device);b->Device=device;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=device;return WdfWaitLockCreate(&a,&b->Lock);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver,PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config;WDF_DRIVER_CONFIG_INIT(&config,BusAdd);
    return WdfDriverCreate(Driver,Registry,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
}
