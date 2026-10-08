/* SPDX-License-Identifier: MIT */
/* Opt-in, bounded ETW capture around the BLE probe. No driver changes. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <tdh.h>

/* TraceLogging metadata and WPP control GUIDs from the matching donor DLLs.
 * First two: Microsoft.Windows.Bluetooth.Gap / Microsoft.Windows.Bluetooth.
 * Remaining: Microsoft.Bluetooth.Service / bthserv / WinRT Bluetooth WPP. */
static const GUID providers[]={
    {0x2aee48b8,0xf498,0x4f2e,{0xa2,0xa2,0x89,0x86,0x65,0xdb,0x5c,0x3e}},
    {0xd951cb3f,0x2cba,0x4a1c,{0x94,0x36,0x6c,0xf2,0xe9,0x04,0xdd,0xe8}},
    {0xfe440530,0x3881,0x4354,{0xa8,0xff,0xbc,0xec,0x2c,0x48,0x85,0x33}},
    {0xca95ac21,0xe6fd,0x4a1b,{0x81,0xbe,0xac,0xf1,0x6f,0xcf,0xc0,0xfc}},
    {0x5acbeb5b,0xfd8c,0x45d4,{0x83,0xf1,0xc8,0xce,0x23,0x03,0x76,0x3c}}
};
typedef struct {
    EVENT_TRACE_PROPERTIES properties;
    WCHAR name[80];
    WCHAR file[120];
} TRACE_SESSION;
static TRACE_SESSION session;
static BYTE information[65536],value[2048];
static ULONG events;
static void text(const char *s){DWORD n;WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,(DWORD)lstrlenA(s),&n,0);}
static void number(const char *label,ULONGLONG v)
{
    char digits[24];unsigned n=0;text(label);
    do{digits[n++]=(char)('0'+v%10);v/=10;}while(v);
    while(n){char c[2]={digits[--n],0};text(c);}text("\r\n");
}
static void wide(const WCHAR *s)
{
    char utf8[1024];int n=WideCharToMultiByte(CP_UTF8,0,s,-1,utf8,sizeof(utf8),0,0);
    if(n>0)text(utf8);else text("<unavailable>");
}
static void copy(WCHAR *out,const WCHAR *in){while((*out++=*in++)!=0){}}
static void hex(const void *data,ULONG count)
{
    const BYTE *bytes=(const BYTE *)data;const char digits[]="0123456789abcdef";ULONG i;
    for(i=0;i<count;i++){char pair[3]={digits[bytes[i]>>4],digits[bytes[i]&15],0};text(pair);}
    text("\r\n");
}
static void WINAPI event(PEVENT_RECORD record)
{
    ULONG bytes=sizeof(information),error,i;PTRACE_EVENT_INFO info=(PTRACE_EVENT_INFO)information;
    if(++events>2048)return;
    number("trace_event=",events);number("trace_pid=",record->EventHeader.ProcessId);
    number("trace_level=",record->EventHeader.EventDescriptor.Level);
    if(record->EventHeader.Flags&EVENT_HEADER_FLAG_TRACE_MESSAGE){
        number("trace_wpp_id=",record->EventHeader.EventDescriptor.Id);
        text("trace_wpp_guid_bytes=");hex(&record->EventHeader.ProviderId,sizeof(GUID));
        number("trace_payload_length=",record->UserDataLength);
        text("trace_payload_prefix=");hex(record->UserData,record->UserDataLength>512?512:record->UserDataLength);
        return;
    }
    error=TdhGetEventInformation(record,0,0,info,&bytes);
    if(error){
        number("trace_information_error=",error);
        number("trace_event_id=",record->EventHeader.EventDescriptor.Id);
        text("trace_provider_bytes=");hex(&record->EventHeader.ProviderId,sizeof(GUID));
        number("trace_payload_length=",record->UserDataLength);
        text("trace_payload_prefix=");hex(record->UserData,record->UserDataLength>512?512:record->UserDataLength);
        return;
    }
    if(info->EventNameOffset && info->EventNameOffset<bytes){text("trace_name=");wide((WCHAR *)(information+info->EventNameOffset));text("\r\n");}
    for(i=0;i<info->TopLevelPropertyCount;i++){
        EVENT_PROPERTY_INFO *property=&info->EventPropertyInfoArray[i];
        PROPERTY_DATA_DESCRIPTOR descriptor;ULONGLONG scalar=0;ULONG size=0,j;
        if(property->Flags&PropertyStruct)continue;
        if(!property->NameOffset || property->NameOffset>=bytes)continue;
        descriptor.PropertyName=(ULONGLONG)(ULONG_PTR)(information+property->NameOffset);
        descriptor.ArrayIndex=~0u;descriptor.Reserved=0;
        error=TdhGetPropertySize(record,0,0,1,&descriptor,&size);
        if(error || !size || size>sizeof(value))continue;
        error=TdhGetProperty(record,0,0,1,&descriptor,size,value);if(error)continue;
        text("trace_property=");wide((WCHAR *)(information+property->NameOffset));text("\r\n");
        if(property->nonStructType.InType==TDH_INTYPE_UNICODESTRING && size>=2 && size%2==0 && !value[size-1] && !value[size-2]){
            text("trace_value=");wide((WCHAR *)value);text("\r\n");
        }else if(property->nonStructType.InType==TDH_INTYPE_ANSISTRING && !value[size-1]){
            text("trace_value=");text((char *)value);text("\r\n");
        }else if(size<=8){
            for(j=0;j<size;j++)scalar|=(ULONGLONG)value[j]<<(j*8);
            number("trace_value=",scalar);
        }else number("trace_value_bytes=",size);
    }
}
void mainCRTStartup(void)
{
    TRACEHANDLE handle=0,reader;ULONG error,i,captureError=0;DWORD childResult=0,wait;
    STARTUPINFOW startup={0};PROCESS_INFORMATION child={0};EVENT_TRACE_LOGFILEW log={0};
    WCHAR command[]=L"X:\\n1\\BluetoothLeScan.exe";
    const WCHAR *args=GetCommandLineW();BOOL replay=FALSE;
    const WCHAR option[]=L"--read-existing";
    for(;*args;args++){
        unsigned j=0;while(option[j] && args[j]==option[j])j++;
        if(!option[j]){replay=TRUE;break;}
    }
    copy(session.name,L"AuroraN1BluetoothScan");copy(session.file,L"X:\\n1\\bluetooth-scan.etl");
    if(replay)goto read_trace;
    session.properties.Wnode.BufferSize=sizeof(session);
    session.properties.Wnode.Flags=WNODE_FLAG_TRACED_GUID;
    session.properties.Wnode.ClientContext=1;
    session.properties.BufferSize=64;session.properties.MinimumBuffers=4;session.properties.MaximumBuffers=16;
    session.properties.MaximumFileSize=8;
    session.properties.LogFileMode=EVENT_TRACE_FILE_MODE_CIRCULAR;
    session.properties.LoggerNameOffset=FIELD_OFFSET(TRACE_SESSION,name);
    session.properties.LogFileNameOffset=FIELD_OFFSET(TRACE_SESSION,file);
    error=StartTraceW(&handle,session.name,&session.properties);number("trace_start_error=",error);
    if(error)ExitProcess(1); /* Never stop an existing session owned by someone else. */
    for(i=0;i<sizeof(providers)/sizeof(providers[0]);i++){
        error=EnableTraceEx2(handle,&providers[i],EVENT_CONTROL_CODE_ENABLE_PROVIDER,i<2?TRACE_LEVEL_VERBOSE:TRACE_LEVEL_WARNING,~0ULL,0,0,0);
        number("trace_enable_provider=",i);number("trace_enable_error=",error);
        if(error)break;
    }
    if(!error){
        startup.cb=sizeof(startup);
        if(CreateProcessW(0,command,0,0,FALSE,0,0,0,&startup,&child)){
            wait=WaitForSingleObject(child.hProcess,55000);number("trace_child_wait=",wait);
            if(wait!=WAIT_OBJECT_0){TerminateProcess(child.hProcess,124);WaitForSingleObject(child.hProcess,5000);}
            GetExitCodeProcess(child.hProcess,&childResult);number("trace_child_exit=",childResult);
            CloseHandle(child.hThread);CloseHandle(child.hProcess);
        }else{error=GetLastError();number("trace_child_create_error=",error);}
    }
    captureError=error;
    error=ControlTraceW(handle,session.name,&session.properties,EVENT_TRACE_CONTROL_STOP);
    number("trace_stop_error=",error);number("trace_events_lost=",session.properties.EventsLost);
    if(error)ExitProcess(2);
read_trace:
    log.LogFileName=session.file;log.ProcessTraceMode=PROCESS_TRACE_MODE_EVENT_RECORD;log.EventRecordCallback=event;
    reader=OpenTraceW(&log);
    if(reader==INVALID_PROCESSTRACE_HANDLE){number("trace_open_error=",GetLastError());ExitProcess(3);}
    error=ProcessTrace(&reader,1,0,0);CloseTrace(reader);
    number("trace_process_error=",error);number("trace_event_count=",events);
    text("AURORA_BLUETOOTH_TRACE_COMPLETE_DIAGNOSTIC_ONLY\r\n");
    ExitProcess(error?4:(captureError?5:(session.properties.EventsLost?6:childResult)));
}
