/* SPDX-License-Identifier: GPL-2.0-only */
/* Windows transport for the native Centauri secondary/IPC protocol described
 * by Linux centauri_ipc.c. This stage stops after firmware memory handoff and
 * the Control CCHI hello. Radio frontend packet queues are a later stage. */
#include "CentauriRuntime.h"
#include "CentauriFtab.h"

static VOID Put16(PUCHAR P,USHORT Value) { RtlCopyMemory(P,&Value,sizeof(Value)); }
static VOID Put32(PUCHAR P,ULONG Value) { RtlCopyMemory(P,&Value,sizeof(Value)); }
static VOID Put64(PUCHAR P,UINT64 Value) { RtlCopyMemory(P,&Value,sizeof(Value)); }
static VOID Write32(PUCHAR Bar,ULONG Offset,ULONG Value)
{ WRITE_REGISTER_ULONG((PULONG)(Bar+Offset),Value); }
static NTSTATUS Config32(BUS_INTERFACE_STANDARD *Bus,ULONG Offset,ULONG Value)
{
    ULONG check=0;
    if(Bus->SetBusData(Bus->Context,PCI_WHICHSPACE_CONFIG,&Value,Offset,4)!=4 ||
       Bus->GetBusData(Bus->Context,PCI_WHICHSPACE_CONFIG,&check,Offset,4)!=4 || check!=Value)
        return STATUS_DEVICE_DATA_ERROR;
    return STATUS_SUCCESS;
}
static NTSTATUS WaitRegister(CEN_RUNTIME *R,PUCHAR Bar,ULONG Offset,ULONG Wanted,
    BOOLEAN Execution,PKEVENT Event,ULONG Milliseconds)
{
    UINT64 deadline=KeQueryInterruptTime()+(UINT64)Milliseconds*10000;
    for(;;) {
        UINT64 now;
        ULONG value;
        LARGE_INTEGER timeout;
        NTSTATUS status;
        /* Clear before reading: a completion interrupt between this read and
         * the wait remains signalled. There is no periodic polling timer. */
        KeClearEvent(Event);
        value=READ_REGISTER_ULONG((PULONG)(Bar+Offset));
        R->Stage=READ_REGISTER_ULONG((PULONG)(Bar+0x8000));
        R->Ipc=READ_REGISTER_ULONG((PULONG)(Bar+0x8050));
        if(value==Wanted)return STATUS_SUCCESS;
        if(value==MAXULONG || (Execution && value==3))return STATUS_IO_DEVICE_ERROR;
        now=KeQueryInterruptTime();
        if(now>=deadline)return STATUS_IO_TIMEOUT;
        timeout.QuadPart=-(LONGLONG)(deadline-now);++R->Waits;
        status=KeWaitForSingleObject(Event,Executive,KernelMode,FALSE,&timeout);
        if(status==STATUS_SUCCESS)++R->Wakes;
        else if(status!=STATUS_TIMEOUT)return status;
    }
}
static NTSTATUS ContextPrepare(CEN_RUNTIME *R,CEN_DART *D)
{
    const ULONG index[4]={0x78,0x7a,0x94,0x96};
    const ULONG transfer=0xb0,completion=0x1b0;
    PUCHAR header;
    UINT64 dma;
    NTSTATUS status=CenDartAllocate(D,1,0x8000,&R->Context);
    if(!NT_SUCCESS(status))return status;
    status=CenDartAllocate(D,1,0x4000,&R->Messages);
    if(!NT_SUCCESS(status))return status;
    header=R->Context.Va;dma=R->Context.DeviceAddress;
    RtlZeroMemory(header,R->Context.Length);
    RtlZeroMemory(R->Messages.Va,R->Messages.Length);
    Put16(header,768);Put16(header+2,0x68);Put64(header+8,dma+0x68);
    for(ULONG i=0;i<4;i++)Put64(header+0x10+8*i,dma+index[i]);
    Put16(header+0x30,1);Put16(header+0x32,13);
    Put64(header+0x34,dma+completion);Put64(header+0x3c,dma+transfer);
    Put16(header+0x44,16);Put16(header+0x46,16);
    Put64(header+0x58,dma+0x2b0);Put64(header+0x60,0);
    return STATUS_SUCCESS;
}
/* The Control channel has sixteen descriptors, with slot zero reserved in
 * message storage. Startup uses four entries and waits for native completion
 * before reusing any state. No timer remains active after this operation. */
static NTSTATUS WaitTail(CEN_RUNTIME *R,ULONG Offset,USHORT Wanted,BOOLEAN Any,
    PKEVENT Event,ULONG Milliseconds)
{
    UINT64 deadline=KeQueryInterruptTime()+(UINT64)Milliseconds*10000;
    for(;;) {
        USHORT tail;UINT64 now;LARGE_INTEGER timeout;NTSTATUS status;
        KeClearEvent(Event);
        tail=*(volatile USHORT *)(R->Context.Va+Offset);
        KeMemoryBarrier();
        if(tail>=16)return STATUS_DEVICE_DATA_ERROR;
        if(Any?tail!=0:tail==Wanted) { if(Any)R->CchiTail=tail;return STATUS_SUCCESS; }
        now=KeQueryInterruptTime();if(now>=deadline)return STATUS_IO_TIMEOUT;
        timeout.QuadPart=-(LONGLONG)(deadline-now);++R->Waits;
        status=KeWaitForSingleObject(Event,Executive,KernelMode,FALSE,&timeout);
        if(status==STATUS_SUCCESS)++R->Wakes;
        else if(status!=STATUS_TIMEOUT)return status;
    }
}
static NTSTATUS MainMessage(CEN_RUNTIME *R,PUCHAR Bar,PKEVENT Event,
    const UCHAR *Payload,ULONG Length)
{
    ULONG head=R->MainHead;PUCHAR entry;NTSTATUS status;
    if(head>=15 || !Length || Length>512)return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(R->Messages.Va+(head+1)*512,Payload,Length);
    entry=R->Context.Va+0xb0+head*16;
    Put32(entry,1|(Length<<8));Put64(entry+4,R->Messages.DeviceAddress+(head+1)*512);
    Put32(entry+12,head+1);KeMemoryBarrier();Write32(Bar,0x9000,head+1);
    status=WaitTail(R,0x7a,(USHORT)(head+1),FALSE,Event,1200);
    if(NT_SUCCESS(status))++R->MainHead;
    return status;
}
static NTSTATUS TransferOpen(CEN_RUNTIME *R,PUCHAR Bar,PKEVENT Event,
    USHORT Ring,CEN_DMA *Buffer,ULONG Footer)
{
    UCHAR message[0x34]={1};ULONG words=Footer/4,shift=0;
    while(shift<4 && !(words&(1u<<shift)))++shift;
    message[2]=(UCHAR)(words>>shift);message[3]=(UCHAR)(shift<<4);
    Put16(message+4,Ring);Put64(message+8,Buffer->DeviceAddress);Put64(message+0x10,MAXULONGLONG);
    Put16(message+0x18,16);Put16(message+0x1a,0xffff);Put16(message+0x1c,Ring);Put16(message+0x1e,0x40);
    return MainMessage(R,Bar,Event,message,sizeof(message));
}
static NTSTATUS MemoryHandoff(CEN_RUNTIME *R,CEN_DART *D,
    BUS_INTERFACE_STANDARD *Bus,ULONG Role,const CHAR Tag[4])
{
    ULONG offset,bytes;NTSTATUS status;CEN_DMA *buffer=&R->Working[Role];
    KeMemoryBarrier();
    status=CenFtabFind(R->Secondary.Va,R->SecondaryBytes,Tag,&offset,&bytes);
    if(!NT_SUCCESS(status))return status;
    status=CenDartAllocate(D,Role+1,bytes,buffer);if(!NT_SUCCESS(status))return status;
    RtlCopyMemory(buffer->Va,R->Secondary.Va+offset,bytes);R->WorkingBytes[Role]=bytes;
    status=CenDartPublish(D,buffer);if(!NT_SUCCESS(status))return status;
    KeMemoryBarrier();status=Config32(Bus,0xf88,(ULONG)buffer->DeviceAddress);
    if(NT_SUCCESS(status))status=Config32(Bus,0xf8c,(ULONG)(buffer->DeviceAddress>>32));
    if(NT_SUCCESS(status))status=Config32(Bus,0xf90,bytes);
    return status;
}
static NTSTATUS CchiStart(CEN_RUNTIME *R,CEN_DART *D,PUCHAR Bar,PKEVENT Event)
{
    const UCHAR setup[4]={9,0,0xff,0xff};
    CEN_DMA *buffers[3]={&R->CchiRx,&R->CchiTx,&R->DebugRx};
    NTSTATUS status;ULONG length;PUCHAR entry;
    for(ULONG i=0;i<3;i++) {
        status=CenDartAllocate(D,1,i==2?0x4000:0x8000,buffers[i]);
        if(!NT_SUCCESS(status))return status;
        RtlZeroMemory(buffers[i]->Va,buffers[i]->Length);
        status=CenDartPublish(D,buffers[i]);if(!NT_SUCCESS(status))return status;
    }
    status=MainMessage(R,Bar,Event,setup,sizeof(setup));if(!NT_SUCCESS(status))return status;
    status=TransferOpen(R,Bar,Event,4,&R->CchiRx,1024);
    if(NT_SUCCESS(status))status=TransferOpen(R,Bar,Event,3,&R->CchiTx,1024);
    if(NT_SUCCESS(status))status=TransferOpen(R,Bar,Event,5,&R->DebugRx,256);
    if(!NT_SUCCESS(status))return status;
    for(ULONG i=0;i<15;i++) {
        entry=R->CchiRx.Va+i*1040;Put32(entry,1|(1024<<8));Put32(entry+12,i+1);
        entry=R->DebugRx.Va+i*272;Put32(entry,1|(256<<8));Put32(entry+12,i+1);
    }
    KeMemoryBarrier();Write32(Bar,0x9010,15);Write32(Bar,0x9014,15);
    entry=R->CchiTx.Va;Put32(entry,1|(64<<8));Put32(entry+12,1);Put16(entry+16,64);
    R->Phase=8;KeMemoryBarrier();Write32(Bar,0x900c,1);
    status=WaitTail(R,0x7a+4*2,0,TRUE,Event,2000);if(!NT_SUCCESS(status))return status;
    entry=R->CchiRx.Va;RtlCopyMemory(&length,entry,sizeof(length));length>>=8;
    if(length<8 || length>1024 || entry[18] || entry[19])return STATUS_DEVICE_PROTOCOL_ERROR;
    R->Phase=9;return STATUS_SUCCESS;
}
NTSTATUS CenRuntimeBoot(CEN_RUNTIME *R,CEN_DART *D,CEN_ROM *Rom,
    PUCHAR Bar,BUS_INTERFACE_STANDARD *Bus,PKEVENT Event,CEN_RADIO_FUNCTION *Radio[2])
{
    ULONG offset,seed,bytes;
    USHORT command=0;
    NTSTATUS status;
    UINT64 started=KeQueryInterruptTime();
    if(!D || !Rom || !Rom->Published || !NT_SUCCESS(Rom->Status) ||
       !Rom->Image.Va || !Rom->Descriptor.Va || !Bar || !Bus ||
       !Bus->GetBusData || !Bus->SetBusData || !Event || !Radio ||
       !Radio[0] || !Radio[1] || R->Attempted)
        return STATUS_INVALID_DEVICE_STATE;
    R->Stage=READ_REGISTER_ULONG((PULONG)(Bar+0x8000));
    if(R->Stage!=1)return STATUS_INVALID_DEVICE_STATE;
    if(Bus->GetBusData(Bus->Context,PCI_WHICHSPACE_CONFIG,&command,4,2)!=2 ||
       (command&6)!=6)return STATUS_DEVICE_NOT_READY;
    R->Attempted=1;R->Phase=1;
    status=CenFtabSecondary(Rom->Image.Va,Rom->ImageBytes,&offset,&seed,&bytes);
    if(!NT_SUCCESS(status))goto done;
    R->SecondaryBytes=bytes;
    status=CenDartAllocate(D,1,bytes,&R->Secondary);
    if(!NT_SUCCESS(status))goto done;
    RtlZeroMemory(R->Secondary.Va,R->Secondary.Length);
    RtlCopyMemory(R->Secondary.Va,Rom->Image.Va+offset,seed);
    status=ContextPrepare(R,D);if(!NT_SUCCESS(status))goto done;
    /* Mark each allocation before publishing any address, including a partial
     * config write. Never reclaim a firmware-visible allocation on timeout. */
    status=CenDartPublish(D,&R->Secondary);if(!NT_SUCCESS(status))goto done;
    R->Published=1;
    status=CenDartPublish(D,&R->Context);if(!NT_SUCCESS(status))goto done;
    status=CenDartPublish(D,&R->Messages);if(!NT_SUCCESS(status))goto done;
    KeMemoryBarrier();
    status=Config32(Bus,0xf88,(ULONG)R->Secondary.DeviceAddress);
    if(NT_SUCCESS(status))status=Config32(Bus,0xf8c,(ULONG)(R->Secondary.DeviceAddress>>32));
    if(NT_SUCCESS(status))status=Config32(Bus,0xf90,bytes);
    if(!NT_SUCCESS(status))goto done;
    R->Phase=2;
    Write32(Bar,0x8044,(ULONG)Rom->Descriptor.DeviceAddress);
    Write32(Bar,0x8048,(ULONG)(Rom->Descriptor.DeviceAddress>>32));
    Write32(Bar,0x804c,0x20);Write32(Bar,0x8074,0x62746632);
    KeMemoryBarrier();Write32(Bar,0x9070,1);
    status=WaitRegister(R,Bar,0x8000,2,TRUE,Event,3000);
    if(!NT_SUCCESS(status))goto done;
    R->Phase=3;
    Write32(Bar,0x907c,1);
    status=WaitRegister(R,Bar,0x8050,1,FALSE,Event,2000);
    if(!NT_SUCCESS(status))goto done;
    R->Phase=4;
    Write32(Bar,0x8054,(ULONG)R->Context.DeviceAddress);
    Write32(Bar,0x8058,(ULONG)(R->Context.DeviceAddress>>32));
    KeMemoryBarrier();Write32(Bar,0x907c,2);
    status=WaitRegister(R,Bar,0x8050,2,FALSE,Event,2000);
    if(!NT_SUCCESS(status))goto done;
    R->Phase=6;
    status=MemoryHandoff(R,D,Bus,0,"mswc");
    if(NT_SUCCESS(status))status=MemoryHandoff(R,D,&Radio[1]->Bus,2,"mswb");
    if(NT_SUCCESS(status))status=MemoryHandoff(R,D,&Radio[0]->Bus,1,"msww");
    if(!NT_SUCCESS(status))goto done;
    R->Phase=7;status=CchiStart(R,D,Bar,Event);
    R->AlphaStage=READ_REGISTER_ULONG((PULONG)(Radio[0]->Bar+8));
    R->BetaStage=READ_REGISTER_ULONG((PULONG)(Radio[1]->Bar+0x18));
done:
    if(!R->Published) {
        CEN_DMA *buffers[3]={&R->Messages,&R->Context,&R->Secondary};
        for(ULONG i=0;i<3;i++)if(buffers[i]->Token) {
            NTSTATUS release=CenDartFreeUnpublished(D,buffers[i]);
            if(!NT_SUCCESS(release))status=release;
        }
    }
    R->Status=status;R->Elapsed100ns=KeQueryInterruptTime()-started;
    return status;
}
