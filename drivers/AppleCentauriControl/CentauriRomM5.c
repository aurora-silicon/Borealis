/* SPDX-License-Identifier: MIT */
/* J714s ROM/preboot upload. The independent Control/Alpha/Beta contexts and
 * port transition are subsequent stages. Keep these buffers pinned after the
 * first descriptor publication, even on timeout or an error response. */
#include "CentauriRom.h"
#include "CentauriFtab.h"

static VOID CenRomTrace(CEN_ROM *R, ULONG Source, ULONG Response, ULONG Stage)
{
    LONG index=InterlockedIncrement(&R->TraceCount)-1;
    if (index<0 || index>=16) return;
    R->Trace[index].Source=Source;R->Trace[index].Response=Response;
    R->Trace[index].Stage=Stage;
    InterlockedExchange(&R->Trace[index].Valid,1);
}

VOID CenRomInterrupt(CEN_ROM *R, PUCHAR Bar)
{
    ULONG response,stage;
    if (!InterlockedCompareExchange(&R->Waiting,0,0)) return;
    response=READ_REGISTER_ULONG((PULONG)(Bar+0x8040));
    stage=READ_REGISTER_ULONG((PULONG)(Bar+0x8000));
    if (response) InterlockedCompareExchange(&R->Acknowledgement,(LONG)response,0);
    CenRomTrace(R,1,response,stage);
}

static NTSTATUS CenRomReadImage(CEN_ROM *R, CEN_DART *D)
{
    DECLARE_CONST_UNICODE_STRING(path,L"\\SystemRoot\\N1\\j714s-ftab.bin");
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION info;
    HANDLE file=NULL;
    LARGE_INTEGER offset={0};
    NTSTATUS status;
    ULONG seedOffset,seedBytes,arenaBytes;
    InitializeObjectAttributes(&attributes,(PUNICODE_STRING)&path,
        OBJ_CASE_INSENSITIVE|OBJ_KERNEL_HANDLE,NULL,NULL);
    status=ZwCreateFile(&file,FILE_READ_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,
        &attributes,&io,NULL,FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ,FILE_OPEN,
        FILE_NON_DIRECTORY_FILE|FILE_SYNCHRONOUS_IO_NONALERT,NULL,0);
    if (!NT_SUCCESS(status)) return status;
    status=ZwQueryInformationFile(file,&io,&info,sizeof(info),FileStandardInformation);
    if (!NT_SUCCESS(status)) goto done;
    if (info.EndOfFile.QuadPart<0x30 || info.EndOfFile.QuadPart>0x4000000) {
        status=STATUS_INVALID_IMAGE_FORMAT;goto done;
    }
    R->ImageBytes=(SIZE_T)info.EndOfFile.QuadPart;
    status=CenDartAllocate(D,1,R->ImageBytes,&R->Image);
    if (!NT_SUCCESS(status)) goto done;
    status=ZwReadFile(file,NULL,NULL,NULL,&io,R->Image.Va,(ULONG)R->ImageBytes,&offset,NULL);
    if (!NT_SUCCESS(status)) goto done;
    if (io.Information!=R->ImageBytes ||
        RtlCompareMemory(R->Image.Va+0x20,"rkosftab",8)!=8) {
        status=STATUS_INVALID_IMAGE_FORMAT;goto done;
    }
    status=CenFtabSecondary(R->Image.Va,R->ImageBytes,&seedOffset,&seedBytes,&arenaBytes);
    if (!NT_SUCCESS(status)) goto done;
    status=CenDartAllocate(D,1,0x4000,&R->Descriptor);
done:
    ZwClose(file);
    return status;
}

NTSTATUS CenRomBoot(CEN_ROM *R, CEN_DART *D, PUCHAR Bar,
                   BUS_INTERFACE_STANDARD *Bus, PKEVENT Event)
{
    NTSTATUS status;
    USHORT command=0;
    ULONG imageLength;
    UINT64 started=KeQueryInterruptTime(), deadline=started+200000000ULL;
    LARGE_INTEGER wait;
    if (R->Attempted || R->Image.Token || R->Descriptor.Token || !D || !Bar ||
        !Bus || !Bus->GetBusData || !Event) return STATUS_INVALID_DEVICE_STATE;
    R->Stage=READ_REGISTER_ULONG((PULONG)(Bar+0x8000));
    R->Response=READ_REGISTER_ULONG((PULONG)(Bar+0x8040));
    if (R->Stage!=0) { status=STATUS_INVALID_DEVICE_STATE;goto done; }
    if (Bus->GetBusData(Bus->Context,PCI_WHICHSPACE_CONFIG,&command,4,sizeof(command))!=sizeof(command) ||
        (command&6)!=6) { status=STATUS_DEVICE_NOT_READY;goto done; }
    status=CenRomReadImage(R,D);
    if (!NT_SUCCESS(status)) goto unpublished;
    /* Native ROM scatter entry: u64 device address, u32 4KiB-rounded length,
     * u32 flags=0, two zero u64s. DART storage is independently16KiB-rounded. */
    imageLength=(ULONG)((R->ImageBytes+0xfff)&~(SIZE_T)0xfff);
    RtlCopyMemory(R->Descriptor.Va,&R->Image.DeviceAddress,sizeof(UINT64));
    RtlCopyMemory(R->Descriptor.Va+8,&imageLength,sizeof(imageLength));
    R->Attempted=1;
    status=CenDartPublish(D,&R->Image);
    if (!NT_SUCCESS(status)) goto done;
    R->Published=1;
    status=CenDartPublish(D,&R->Descriptor);
    if (!NT_SUCCESS(status)) goto done;
    KeClearEvent(Event);
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)(Bar+0x807c),0x00086050); /* ADT board8/chip6050 */
    WRITE_REGISTER_ULONG((PULONG)(Bar+0x803c),0);
    WRITE_REGISTER_ULONG((PULONG)(Bar+0x8044),(ULONG)R->Descriptor.DeviceAddress);
    WRITE_REGISTER_ULONG((PULONG)(Bar+0x8048),(ULONG)(R->Descriptor.DeviceAddress>>32));
    WRITE_REGISTER_ULONG((PULONG)(Bar+0x804c),0x20);
    KeMemoryBarrier();
    started=KeQueryInterruptTime();deadline=started+200000000ULL;
    InterlockedExchange(&R->Waiting,1);
    WRITE_REGISTER_ULONG((PULONG)(Bar+0x9000),1);
    for (;;) {
        UINT64 now;
        ULONG observed=0;
        /* Clear before checking status so an interrupt racing the check
         * remains visible to the wait. No periodic timer or busy polling. */
        KeClearEvent(Event);
        /* Match Linux's two phases: preserve the upload acknowledgement
         * while waiting separately for the preboot execution stage. The ISR also
         * latches it before deferring the notification to a DPC. */
        if (!InterlockedCompareExchange(&R->Acknowledgement,0,0)) {
            observed=READ_REGISTER_ULONG((PULONG)(Bar+0x8040));
            if (observed) InterlockedCompareExchange(&R->Acknowledgement,(LONG)observed,0);
        }
        R->Response=(ULONG)InterlockedCompareExchange(&R->Acknowledgement,0,0);
        R->Stage=READ_REGISTER_ULONG((PULONG)(Bar+0x8000));
        CenRomTrace(R,0,observed,R->Stage);
        if (R->Response==1 && R->Stage==4) { status=STATUS_SUCCESS;break; }
        if ((R->Response && R->Response!=1) || (R->Stage && R->Stage!=4)) {
            status=STATUS_IO_DEVICE_ERROR;break;
        }
        now=KeQueryInterruptTime();
        if (now>=deadline) { status=STATUS_IO_TIMEOUT;break; }
        wait.QuadPart=-(LONGLONG)(deadline-now);
        ++R->Waits;
        status=KeWaitForSingleObject(Event,Executive,KernelMode,FALSE,&wait);
        if (status==STATUS_SUCCESS) ++R->Wakes;
        else if (status!=STATUS_TIMEOUT) break;
    }
    goto done;
unpublished:
    if (R->Descriptor.Token && !NT_SUCCESS(CenDartFreeUnpublished(D,&R->Descriptor))) R->Attempted=1;
    if (R->Image.Token && !NT_SUCCESS(CenDartFreeUnpublished(D,&R->Image))) R->Attempted=1;
done:
    InterlockedExchange(&R->Waiting,0);
    R->Elapsed100ns=KeQueryInterruptTime()-started;
    R->Status=status;
    return status;
}
