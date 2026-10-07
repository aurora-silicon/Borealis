/* SPDX-License-Identifier: MIT */
/* Shared Windows PPM frontend. CPU identities, units and transitions belong
 * to the selected hardware backend, not to this policy-facing interface. */
#include "AppleCpuFreqBackend.h"
#include <pepfx.h>
#include <wdmsec.h>
#include "AppleCpuFreqPepIoctl.h"
typedef struct { BOOLEAN Registered;ULONG Domain;POHANDLE Kernel; } CPU;
typedef struct { KSPIN_LOCK Lock;APPLE_CPUFREQ_DOMAIN_CAPS Caps;volatile LONG64 Requests,Failures;ULONG Current;NTSTATUS LastStatus; } DOMAIN;
typedef APPLE_CPUFREQ_PEP_STATUS STATUS_OUT;
static CPU Cpus[APPLE_CPUFREQ_MAX_CPUS];
static DOMAIN Domains[APPLE_CPUFREQ_MAX_DOMAINS];
static ULONG DomainCount;
static volatile LONG RegisteredProcessors;
static volatile LONG64 Notifications[64];
static NTSTATUS RegistrationStatus;
static PEP_KERNEL_INFORMATION KernelInfo;
static UNICODE_STRING Link;
/* Explicit isolation test: compare normal hardware-backed reads with the
 * last completed transition. Never enabled in a normal build. */
#ifndef APPLE_CPUFREQ_FEEDBACK_CACHE_DIAGNOSTIC
#define APPLE_CPUFREQ_FEEDBACK_CACHE_DIAGNOSTIC 0
#endif
#if APPLE_CPUFREQ_FEEDBACK_CACHE_DIAGNOSTIC
static ULONG DiagnosticFrequency[APPLE_CPUFREQ_MAX_DOMAINS][32];
#endif
/* Startup evidence survives a rejected DriverEntry in the service's own
 * registry key. No steady-state hardware or filesystem logging. */
static HANDLE EntryTrace;
static void entry_trace(ULONG phase,NTSTATUS status)
{
    if(!EntryTrace)return;
    UNICODE_STRING name;RtlInitUnicodeString(&name,L"EntryPhase");
    ZwSetValueKey(EntryTrace,&name,0,REG_DWORD,&phase,sizeof(phase));
    RtlInitUnicodeString(&name,L"EntryStatus");
    ZwSetValueKey(EntryTrace,&name,0,REG_DWORD,&status,sizeof(status));
}
static NTSTATUS entry_done(ULONG phase,NTSTATUS status)
{
    entry_trace(phase,status);
    if(EntryTrace){ZwClose(EntryTrace);EntryTrace=NULL;}
    return status;
}
static BOOLEAN device_notify(ULONG n,PVOID data)
{
    ULONG uid,domain;
    if(!data)return FALSE;
    /* Callback acceptance describes notification handling, not ownership.
     * Acknowledge known prepare/abandon requests even for unrelated devices. */
    if(n==PEP_DPM_PREPARE_DEVICE){PPEP_PREPARE_DEVICE p=data;p->DeviceAccepted=AppleCpuFreqBackendIdentifyProcessor(p->DeviceId,&uid,&domain);return TRUE;}
    if(n==PEP_DPM_ABANDON_DEVICE){PPEP_ABANDON_DEVICE p=data;p->DeviceAccepted=AppleCpuFreqBackendIdentifyProcessor(p->DeviceId,&uid,&domain);return TRUE;}
    if(n==PEP_DPM_REGISTER_DEVICE){
        PPEP_REGISTER_DEVICE_V2 p=data;
        p->DeviceAccepted=PepDeviceNotAccepted;p->DeviceHandle=NULL;
        if(!AppleCpuFreqBackendIdentifyProcessor(p->DeviceId,&uid,&domain)||uid>=APPLE_CPUFREQ_MAX_CPUS)return TRUE;
        CPU *c=&Cpus[uid];c->Domain=domain;c->Kernel=p->KernelHandle;
        if(!c->Registered){c->Registered=TRUE;InterlockedIncrement(&RegisteredProcessors);}
        p->DeviceHandle=(PEPHANDLE)c;p->DeviceAccepted=PepDeviceAccepted;return TRUE;
    }
    if(n==PEP_DPM_WORK){((PPEP_WORK)data)->NeedWork=FALSE;return TRUE;}
    return FALSE;
}
static BOOLEAN processor_notify(PEPHANDLE handle,ULONG n,PVOID data)
{
    if(n<64)InterlockedIncrement64(&Notifications[n]);
    if(!data)return FALSE;
    if(n==PEP_NOTIFY_PPM_QUERY_PLATFORM_STATES){((PPEP_PPM_QUERY_PLATFORM_STATES)data)->PlatformStateCount=0;return TRUE;}
    /* Domain queries identify a domain through the input buffer, rather than
     * a processor handle. Preserve DomainId: PoFx checks read-only inputs. */
    if(n==PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO){
        PPEP_PPM_QUERY_DOMAIN_INFO p=data;
        if(p->DomainId>=DomainCount)return FALSE;
        p->CoordinationType=PROCESSOR_DOMAIN_COORDINATION_SW_ANY;
        p->IdleProcessorsDiscounted=FALSE;
        p->SchedulerDirectedTransitionsSupported=FALSE;
        p->AffinitizePerfSet=FALSE;
        p->WorstCaseTransitionLatency=20000;
        p->WorstCaseTransitionOverhead=20000;
        return TRUE;
    }
    ULONG_PTR first=(ULONG_PTR)Cpus,at=(ULONG_PTR)handle;
    if(at<first || at-first>=sizeof(Cpus) || (at-first)%sizeof(CPU))return FALSE;
    CPU *cpu=(CPU *)handle;if(!cpu->Registered || cpu->Domain>=DomainCount)return FALSE;
    DOMAIN *d=&Domains[cpu->Domain];
    switch(n){
    case PEP_NOTIFY_PPM_QUERY_CAPABILITIES:{PPEP_PPM_QUERY_CAPABILITIES p=data;RtlZeroMemory(p,sizeof(*p));p->FeedbackCounterCount=2;p->PerformanceStatesSupported=TRUE;return TRUE;}
    case PEP_NOTIFY_PPM_QUERY_FEEDBACK_COUNTERS:{
        PPEP_PPM_QUERY_FEEDBACK_COUNTERS p=data;if(p->Count!=2)return FALSE;
        PPEP_PROCESSOR_FEEDBACK_COUNTER counters=p->Counters;
        RtlZeroMemory(counters,2*sizeof(*counters));
        counters[0].Type=PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        counters[0].Counter=PROCESSOR_FEEDBACK_COUNTER_FREQUENCY;
        counters[0].NominalRate=AppleCpuFreqBackendFrequency(cpu->Domain,d->Caps.Maximum);
        counters[1].Type=PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        counters[1].Counter=PROCESSOR_FEEDBACK_COUNTER_PERFORMANCE;
        counters[1].NominalRate=d->Caps.Maximum;
        return counters[0].NominalRate!=0;
    }
    case PEP_NOTIFY_PPM_FEEDBACK_READ:{
        PPEP_PPM_FEEDBACK_READ p=data;
        if(p->CounterIndex>1)return FALSE;
#if APPLE_CPUFREQ_FEEDBACK_CACHE_DIAGNOSTIC
        ULONG current=(ULONG)InterlockedCompareExchange((volatile LONG *)&d->Current,0,0);
        p->InstantaneousValue=p->CounterIndex?current:DiagnosticFrequency[cpu->Domain][current];
#else
        p->InstantaneousValue=p->CounterIndex?AppleCpuFreqBackendCurrent(cpu->Domain):AppleCpuFreqBackendFrequency(cpu->Domain,0);
#endif
        return p->InstantaneousValue!=0 && p->InstantaneousValue!=MAXULONG;
    }
    case PEP_NOTIFY_PPM_PERF_CONSTRAINTS:{PPEP_PPM_PERF_CONSTRAINTS p=data;p->GuaranteedPerformanceLimit=d->Caps.Maximum;p->LimitReasons=0;return TRUE;}
    case PEP_NOTIFY_PPM_PERF_CHECK_COMPLETE:return TRUE;
    case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES:{PPEP_PPM_QUERY_PERF_CAPABILITIES p=data;p->HighestPerformance=d->Caps.Maximum;p->NominalPerformance=d->Caps.Maximum;p->LowestNonlinearPerformance=d->Caps.Minimum;p->LowestPerformance=d->Caps.Minimum;p->DomainId=cpu->Domain;p->DomainMembers=d->Caps.Members;return TRUE;}
    case PEP_NOTIFY_PPM_PERF_SET:{
        PPEP_PPM_PERF_SET p=data;ULONG lo=p->MinimumPerformance,hi=p->MaximumPerformance,want=p->DesiredPerformance;
        if(lo<d->Caps.Minimum)lo=d->Caps.Minimum;if(hi>d->Caps.Maximum)hi=d->Caps.Maximum;
        if(lo>hi)return FALSE;if(want<lo)want=lo;if(want>hi)want=hi;
        KeAcquireSpinLockAtDpcLevel(&d->Lock);InterlockedIncrement64(&d->Requests);
        d->LastStatus=AppleCpuFreqBackendSet(cpu->Domain,want);
        if(NT_SUCCESS(d->LastStatus))d->Current=want;else InterlockedIncrement64(&d->Failures);
        BOOLEAN ok=NT_SUCCESS(d->LastStatus);KeReleaseSpinLockFromDpcLevel(&d->Lock);return ok;
    }
    case PEP_NOTIFY_PPM_QUERY_PERF_EPP_SUPPORT:((PPEP_PPM_QUERY_PERF_EPP_SUPPORT)data)->EnergyPerformancePreferenceSupported=FALSE;return TRUE;
    case PEP_NOTIFY_PPM_QUERY_AUTONOMOUS_SUPPORT:((PPEP_PPM_QUERY_PERF_AUTONOMOUS_SUPPORT)data)->AutonomousCapability=PROCESSOR_AUTONOMOUS_CAPABILITY_UNSUPPORTED;return TRUE;
    default:return FALSE;
    }
}
static NTSTATUS dispatch(PDEVICE_OBJECT dev,PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);PIO_STACK_LOCATION s=IoGetCurrentIrpStackLocation(irp);NTSTATUS status=STATUS_SUCCESS;ULONG_PTR size=0;
    if(s->MajorFunction==IRP_MJ_DEVICE_CONTROL){
        if(s->Parameters.DeviceIoControl.IoControlCode!=IOCTL_APPLE_CPUFREQ_PEP_GET_STATUS)status=STATUS_INVALID_DEVICE_REQUEST;
        else if(s->Parameters.DeviceIoControl.OutputBufferLength<sizeof(STATUS_OUT))status=STATUS_BUFFER_TOO_SMALL;
        else {STATUS_OUT *v=irp->AssociatedIrp.SystemBuffer;RtlZeroMemory(v,sizeof(*v));v->Version=1;v->Domains=DomainCount;v->RegisteredProcessors=(ULONG)RegisteredProcessors;v->RegistrationStatus=RegistrationStatus;
            for(ULONG i=0;i<64;i++)v->Notifications[i]=(ULONGLONG)InterlockedCompareExchange64(&Notifications[i],0,0);
            for(ULONG i=0;i<DomainCount;i++){DOMAIN *d=&Domains[i];KIRQL old;KeAcquireSpinLock(&d->Lock,&old);v->Domain[i].Minimum=d->Caps.Minimum;v->Domain[i].Maximum=d->Caps.Maximum;v->Domain[i].Members=d->Caps.Members;v->Domain[i].Current=d->Current;v->Domain[i].Requests=(ULONGLONG)d->Requests;v->Domain[i].Failures=(ULONGLONG)d->Failures;v->Domain[i].LastStatus=d->LastStatus;KeReleaseSpinLock(&d->Lock,old);}size=sizeof(*v);
        }
    }else if(s->MajorFunction!=IRP_MJ_CREATE && s->MajorFunction!=IRP_MJ_CLOSE)status=STATUS_INVALID_DEVICE_REQUEST;
    irp->IoStatus.Status=status;irp->IoStatus.Information=size;IoCompleteRequest(irp,IO_NO_INCREMENT);return status;
}
NTSTATUS DriverEntry(PDRIVER_OBJECT driver,PUNICODE_STRING registry)
{
    OBJECT_ATTRIBUTES attributes;InitializeObjectAttributes(&attributes,registry,OBJ_CASE_INSENSITIVE|OBJ_KERNEL_HANDLE,NULL,NULL);
    if(!NT_SUCCESS(ZwOpenKey(&EntryTrace,KEY_SET_VALUE,&attributes)))EntryTrace=NULL;
    entry_trace(1,STATUS_PENDING);
    NTSTATUS status=AppleCpuFreqBackendInitialize(&DomainCount);
    if(!NT_SUCCESS(status))return entry_done(2,status);
    if(!DomainCount||DomainCount>APPLE_CPUFREQ_MAX_DOMAINS)return entry_done(2,STATUS_NOT_SUPPORTED);
    for(ULONG i=0;i<DomainCount;i++){KeInitializeSpinLock(&Domains[i].Lock);if(!AppleCpuFreqBackendDomainCaps(i,&Domains[i].Caps))return entry_done(3,STATUS_DEVICE_CONFIGURATION_ERROR);Domains[i].Current=AppleCpuFreqBackendCurrent(i);}
#if APPLE_CPUFREQ_FEEDBACK_CACHE_DIAGNOSTIC
    for(ULONG i=0;i<DomainCount;i++)for(ULONG state=Domains[i].Caps.Minimum;state<=Domains[i].Caps.Maximum;state++){
        ULONG mhz=AppleCpuFreqBackendFrequency(i,state);
        if(!mhz)return entry_done(3,STATUS_DEVICE_CONFIGURATION_ERROR);
        DiagnosticFrequency[i][state]=mhz;
    }
#endif
    UNICODE_STRING name;RtlInitUnicodeString(&name,L"\\Device\\AuroraCpuFreq");
    RtlInitUnicodeString(&Link,L"\\DosDevices\\AuroraCpuFreq");
    UNICODE_STRING sddl;RtlInitUnicodeString(&sddl,L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    static const GUID cls={0x0b25d5ca,0x304b,0x4cf3,{0x97,0xc3,0x74,0xc6,0x84,0x5b,0x4d,0x6a}};
    entry_trace(4,STATUS_PENDING);
    PDEVICE_OBJECT device;status=IoCreateDeviceSecure(driver,0,&name,0x8a31,FILE_DEVICE_SECURE_OPEN,FALSE,&sddl,&cls,&device);if(!NT_SUCCESS(status))return entry_done(4,status);
    driver->MajorFunction[IRP_MJ_CREATE]=dispatch;driver->MajorFunction[IRP_MJ_CLOSE]=dispatch;driver->MajorFunction[IRP_MJ_DEVICE_CONTROL]=dispatch;
    status=IoCreateSymbolicLink(&Link,&name);if(!NT_SUCCESS(status)){IoDeleteDevice(device);return entry_done(5,status);}
    PEP_INFORMATION p={0};p.Version=PEP_INFORMATION_VERSION;p.Size=sizeof(p);p.AcceptDeviceNotification=device_notify;p.AcceptProcessorNotification=processor_notify;
    KernelInfo.Version=PEP_KERNEL_INFORMATION_VERSION;KernelInfo.Size=sizeof(KernelInfo);
    entry_trace(6,STATUS_PENDING);
    RegistrationStatus=PoFxRegisterPlugin(&p,&KernelInfo);
    if(!NT_SUCCESS(RegistrationStatus)){IoDeleteSymbolicLink(&Link);IoDeleteDevice(device);return entry_done(6,RegistrationStatus);}
    /* PoFx has no unregister operation. Keep callbacks and backend resident
     * until reboot; neither code nor their mappings are pageable. */
    driver->DriverUnload=NULL;device->Flags|=DO_BUFFERED_IO;device->Flags&=~DO_DEVICE_INITIALIZING;return entry_done(7,STATUS_SUCCESS);
}
