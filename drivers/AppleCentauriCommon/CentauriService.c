/* SPDX-License-Identifier: MIT */
#include "Centauri.h"
typedef struct _CEN_WORK_CONTEXT { CEN_SERVICE *Service; } CEN_WORK_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CEN_WORK_CONTEXT,CenWorkGet);
EVT_WDF_WORKITEM CenServiceWork;
VOID CenServiceNotify(PVOID Context,ULONG Messages)
{
    CEN_SERVICE *s=Context;KIRQL irql;
    KeAcquireSpinLock(&s->Lock,&irql);
    if(!s->Stopping) {
        s->Pending|=Messages?Messages:1;
        if(!s->Queued) {s->Queued=TRUE;WdfWorkItemEnqueue(s->Work);}
    }
    KeReleaseSpinLock(&s->Lock,irql);
}
VOID CenServiceWork(WDFWORKITEM Work)
{
    CEN_SERVICE *s=CenWorkGet(Work)->Service;KIRQL irql;
    for(ULONG pass=0;pass<8;pass++) {
        ULONG messages;BOOLEAN healthy;
        KeAcquireSpinLock(&s->Lock,&irql);
        if(s->Stopping) {s->Pending=0;s->Queued=FALSE;KeReleaseSpinLock(&s->Lock,irql);return;}
        messages=s->Pending;s->Pending=0;KeReleaseSpinLock(&s->Lock,irql);
        healthy=s->Process(s->Context,messages);
        KeAcquireSpinLock(&s->Lock,&irql);
        if(!healthy)s->Stopping=TRUE;
        if(s->Stopping || !s->Pending || pass==7) {
            s->Queued=FALSE;
            if(s->Pending && !s->Stopping) {s->Queued=TRUE;WdfWorkItemEnqueue(s->Work);}
            KeReleaseSpinLock(&s->Lock,irql);return;
        }
        KeReleaseSpinLock(&s->Lock,irql);
    }
}
NTSTATUS CenServiceCreate(WDFDEVICE Device,CEN_SERVICE *Service,CEN_SERVICE_PROCESS Process,PVOID Context)
{
    WDF_OBJECT_ATTRIBUTES attributes;WDF_WORKITEM_CONFIG config;NTSTATUS status;
    RtlZeroMemory(Service,sizeof(*Service));KeInitializeSpinLock(&Service->Lock);
    Service->Stopping=TRUE;Service->Process=Process;Service->Context=Context;
    WDF_WORKITEM_CONFIG_INIT(&config,CenServiceWork);config.AutomaticSerialization=FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,CEN_WORK_CONTEXT);attributes.ParentObject=Device;
    status=WdfWorkItemCreate(&config,&attributes,&Service->Work);
    if(NT_SUCCESS(status))CenWorkGet(Service->Work)->Service=Service;
    return status;
}
NTSTATUS CenServiceStart(CEN_DEVICE *Bus,CEN_SERVICE *Service)
{
    KIRQL irql;NTSTATUS status;
    KeAcquireSpinLock(&Service->Lock,&irql);Service->Stopping=FALSE;KeReleaseSpinLock(&Service->Lock,irql);
    status=CenSetInterruptCallback(Bus,CenServiceNotify,Service);
    if(!NT_SUCCESS(status)) {CenServiceStop(Bus,Service);return status;}
    /* Recheck after arming, including completions produced during startup. */
    CenServiceNotify(Service,MAXULONG);return STATUS_SUCCESS;
}
VOID CenServiceStop(CEN_DEVICE *Bus,CEN_SERVICE *Service)
{
    KIRQL irql;
    KeAcquireSpinLock(&Service->Lock,&irql);Service->Stopping=TRUE;KeReleaseSpinLock(&Service->Lock,irql);
    CenDetachInterrupts(Bus);
    if(Service->Work)WdfWorkItemFlush(Service->Work);
}
