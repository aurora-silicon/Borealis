/* SPDX-License-Identifier: MIT */
/* Read-only service/process inventory for minimal WinPE without tasklist/MUI. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <TlHelp32.h>
#include <winsvc.h>
static void text(const char *s){DWORD n;WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,(DWORD)lstrlenA(s),&n,0);}
static void number(const char *label,ULONGLONG v)
{
    char digits[24];unsigned n=0;text(label);
    do{digits[n++]=(char)('0'+v%10);v/=10;}while(v);
    while(n){char c[2]={digits[--n],0};text(c);}text("\r\n");
}
static void wide(const WCHAR *s)
{
    char bytes[1024];int n=WideCharToMultiByte(CP_UTF8,0,s,-1,bytes,sizeof(bytes),0,0);
    if(n>0)text(bytes);text("\r\n");
}
static void serviceModules(DWORD pid)
{
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPMODULE,pid);MODULEENTRY32W m;
    if(snap==INVALID_HANDLE_VALUE){number("service_module_error=",GetLastError());return;}
    m.dwSize=sizeof(m);
    if(Module32FirstW(snap,&m))do{
        text("service_module=");wide(m.szModule);
    }while(Module32NextW(snap,&m));
    else number("service_module_first_error=",GetLastError());
    CloseHandle(snap);
}
void mainCRTStartup(void)
{
    static const WCHAR *const names[]={L"bthserv",L"RpcSs",L"RpcEptMapper",L"PlugPlay",L"DcomLaunch",L"EventLog"};
    SC_HANDLE scm=OpenSCManagerW(0,0,SC_MANAGER_CONNECT);HANDLE snapshot;
    PROCESSENTRY32W process;unsigned i;
    if(!scm)number("scm_open_error=",GetLastError());
    else {
        for(i=0;i<sizeof(names)/sizeof(names[0]);++i){
            SERVICE_STATUS_PROCESS status;DWORD needed=0;SC_HANDLE service;
            text("service=");wide(names[i]);service=OpenServiceW(scm,names[i],SERVICE_QUERY_STATUS);
            if(!service){number("service_open_error=",GetLastError());continue;}
            if(QueryServiceStatusEx(service,SC_STATUS_PROCESS_INFO,(BYTE *)&status,sizeof(status),&needed)){
                number("service_state=",status.dwCurrentState);number("service_pid=",status.dwProcessId);
                number("service_win32_exit=",status.dwWin32ExitCode);number("service_specific_exit=",status.dwServiceSpecificExitCode);
                number("service_checkpoint=",status.dwCheckPoint);number("service_wait_hint=",status.dwWaitHint);
                if(i==0 && status.dwProcessId)serviceModules(status.dwProcessId);
            }else number("service_query_error=",GetLastError());
            CloseServiceHandle(service);
        }
        CloseServiceHandle(scm);
    }
    snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if(snapshot==INVALID_HANDLE_VALUE){number("process_snapshot_error=",GetLastError());ExitProcess(1);}
    process.dwSize=sizeof(process);
    if(Process32FirstW(snapshot,&process))do{
        number("process_pid=",process.th32ProcessID);number("process_parent=",process.th32ParentProcessID);
        number("process_threads=",process.cntThreads);text("process_image=");wide(process.szExeFile);
    }while(Process32NextW(snapshot,&process));
    else number("process_first_error=",GetLastError());
    CloseHandle(snapshot);text("AURORA_WINPE_RUNTIME_INSPECT_DONE\r\n");ExitProcess(0);
}
