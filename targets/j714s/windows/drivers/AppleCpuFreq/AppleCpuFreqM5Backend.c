/* SPDX-License-Identifier: MIT */
#include "AppleCpuFreqBackend.h"
#include <stdint.h>
extern ULONGLONG AppleCpuFreqHvc(ULONGLONG,ULONGLONG,ULONGLONG,ULONGLONG);
#define DVFS_MAGIC UINT64_C(0x44564653)
static ULONGLONG request(ULONG op,ULONG c,ULONG value)
{ return AppleCpuFreqHvc(DVFS_MAGIC,op,c,value); }
NTSTATUS AppleCpuFreqBackendInitialize(ULONG *domains)
{
    if(request(0,0,0)!=UINT64_C(0x4456465300000001)) return STATUS_NOT_SUPPORTED;
    for(ULONG i=0;i<3;i++){
        APPLE_CPUFREQ_DOMAIN_CAPS c;
        if(!AppleCpuFreqBackendDomainCaps(i,&c)) return STATUS_DEVICE_CONFIGURATION_ERROR;
        if(!AppleCpuFreqBackendFrequency(i,2)||!AppleCpuFreqBackendFrequency(i,c.Maximum))return STATUS_DEVICE_CONFIGURATION_ERROR;
        ULONG current=AppleCpuFreqBackendCurrent(i);
        if(current<c.Minimum || current>c.Maximum) return STATUS_DEVICE_CONFIGURATION_ERROR;
        /* Match the Linux handoff: publish the completed inherited state to
         * PMP even if the ACC command does not need to change. */
        if(!NT_SUCCESS(AppleCpuFreqBackendSet(i,current))) return STATUS_IO_DEVICE_ERROR;
    }
    *domains=3;return STATUS_SUCCESS;
}
BOOLEAN AppleCpuFreqBackendDomainCaps(ULONG domain,APPLE_CPUFREQ_DOMAIN_CAPS *c)
{
    ULONGLONG max=request(1,domain,0),members=request(4,domain,0);
    if(domain>=3 || max<2 || max>31 || !members || members>6)return FALSE;
    c->Minimum=2;c->Maximum=(ULONG)max;c->Members=(ULONG)members;return TRUE;
}
BOOLEAN AppleCpuFreqBackendIdentifyProcessor(PCUNICODE_STRING name,ULONG *uid,ULONG *domain)
{
    /* Only this backend knows the Mu CPU namespace. Accept both ACPI
     * renderings of _SB, and never identify a processor by callback order. */
    if(!name || !name->Buffer || (name->Length!=18 && name->Length!=20))return FALSE;
    ULONG n=name->Length/sizeof(WCHAR);PCWSTR p=name->Buffer;
    if(p[0]!=L'\\' || p[1]!=L'_' || p[2]!=L'S' || p[3]!=L'B' ||
       (n==10 && p[4]!=L'_') || p[n-5]!=L'.' || p[n-4]!=L'C' || p[n-3]!=L'P' ||
       p[n-2]<L'0' || p[n-2]>L'1' || p[n-1]<L'0' || p[n-1]>L'9')return FALSE;
    ULONG id=(ULONG)(p[n-2]-L'0')*10+(ULONG)(p[n-1]-L'0');
    ULONGLONG d=request(5,id,0);if(id>=18 || d>=3)return FALSE;
    *uid=id;*domain=(ULONG)d;return TRUE;
}
NTSTATUS AppleCpuFreqBackendSet(ULONG domain,ULONG state)
{ return request(3,domain,state)==0?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR; }
ULONG AppleCpuFreqBackendCurrent(ULONG domain)
{ ULONGLONG s=request(2,domain,0);return s<=31?(ULONG)s:MAXULONG; }

ULONG AppleCpuFreqBackendFrequency(ULONG domain,ULONG state)
{ ULONGLONG mhz=request(6,domain,state);return mhz>=100 && mhz<=10000?(ULONG)mhz:0; }
