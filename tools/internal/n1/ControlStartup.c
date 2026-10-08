/* SPDX-License-Identifier: MIT */
/* One cold-start sequence. Mutating IOCTLs are never retried. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <bthdef.h>
#include <bthioctl.h>
#include "../../../drivers/AppleCentauriControl/ControlStatus.h"
#include "../../../drivers/AppleCentauriWifi/CentauriWifiIoctl.h"

static void text(const char *s)
{
    DWORD n;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,(DWORD)lstrlenA(s),&n,0);
}
static void field(const char *name,ULONG value)
{
    char digits[10];unsigned n=0;
    text(name);
    do {digits[n++]=(char)('0'+value%10);value/=10;} while(value);
    while(n) {char c[2]={digits[--n],0};text(c);}
    text("\r\n");
}
static HANDLE open_control(DWORD access)
{
    return CreateFileW(L"\\\\.\\AppleCentauriControl",access,
        FILE_SHARE_READ|FILE_SHARE_WRITE,0,OPEN_EXISTING,0,0);
}
static BOOL status(CEN_CONTROL_STATUS *s)
{
    DWORD bytes=0,error;BOOL ok;
    HANDLE h=open_control(GENERIC_READ);
    if(h==INVALID_HANDLE_VALUE)return FALSE;
    ok=DeviceIoControl(h,IOCTL_CEN_CONTROL_STATUS,0,0,s,sizeof(*s),&bytes,0);
    error=GetLastError();CloseHandle(h);
    if(!ok){SetLastError(error);return FALSE;}
    if(bytes!=sizeof(*s)||s->Size!=sizeof(*s)||s->Version!=CEN_CONTROL_STATUS_VERSION) {
        SetLastError(ERROR_REVISION_MISMATCH);return FALSE;
    }
    return TRUE;
}
static void fail(const char *stage,ULONG error)
{
    text("AURORA_N1_STARTUP_FAILED stage=");text(stage);text("\r\n");
    field("error=",error);ExitProcess(1);
}
static void mutate(const char *stage,DWORD code)
{
    DWORD bytes=0,error;BOOL ok;
    HANDLE h=open_control(GENERIC_READ|GENERIC_WRITE);
    text("AURORA_N1_STARTUP_STAGE=");text(stage);text("\r\n");
    if(h==INVALID_HANDLE_VALUE)fail(stage,GetLastError());
    ok=DeviceIoControl(h,code,0,0,0,0,&bytes,0);
    error=GetLastError();CloseHandle(h);
    if(!ok)fail(stage,error);
}
static void required_status(CEN_CONTROL_STATUS *s,const char *stage)
{
    if(!status(s))fail(stage,GetLastError());
    field("phase=",s->Phase);field("runtime_phase=",s->RuntimePhase);
}
void mainCRTStartup(void)
{
    static CEN_CONTROL_STATUS s;
    ULONGLONG deadline;
    /* Driver installation can complete before the physical owner binds. Wait
     * for its read-only readiness contract instead of restarting an already
     * Started PCI device. No firmware command is issued during this wait. */
    deadline=GetTickCount64()+30000;
    for(;;) {
        if(status(&s)) {
            if(s.Phase==3)break;
            if(s.RomAttempted || s.RomPublished || s.RuntimeAttempted ||
               s.RuntimePublished || s.ResetRequestState || s.ExposedRadios || s.DmaPoisoned)
                fail("cold-preflight",ERROR_INVALID_STATE);
        } else if(GetLastError()==ERROR_REVISION_MISMATCH) {
            fail("cold-status-abi",ERROR_REVISION_MISMATCH);
        }
        if(GetTickCount64()>=deadline)fail("cold-owner-timeout",WAIT_TIMEOUT);
        Sleep(200);
    }
    field("phase=",s.Phase);field("runtime_phase=",s.RuntimePhase);
    if(s.Phase!=3 || s.RomAttempted || s.RomPublished || s.RuntimeAttempted ||
       s.RuntimePublished || s.ResetRequestState || s.ExposedRadios || s.DmaPoisoned)
        fail("cold-preflight",ERROR_INVALID_STATE);
    mutate("rom",IOCTL_CEN_CONTROL_ROM_BOOT);
    required_status(&s,"rom-postcondition");
    if(s.Phase!=4 || s.RomStatus || !s.RomPublished)
        fail("rom-postcondition",ERROR_INVALID_STATE);
    mutate("arm-reset",IOCTL_CEN_CONTROL_RESET_ARM);
    required_status(&s,"arm-postcondition");
    if(s.ResetArmStatus || s.ResetBackend[0] || s.ResetBackend[3]!=1)
        fail("arm-postcondition",ERROR_INVALID_STATE);
    mutate("request-reset",IOCTL_CEN_CONTROL_RESET_REQUEST);
    deadline=GetTickCount64()+30000;
    for(;;) {
        if(status(&s)) {
            if(s.ResetRequestState==2 && s.ResetRequestStatus)
                fail("reset-completion",s.ResetRequestStatus);
            if(s.Phase==5 && s.ResetRequestState==2 && !s.ResetRequestStatus &&
               s.Radio[0].Identity==0x1902106b && s.Radio[1].Identity==0x1903106b &&
               s.Radio[0].Ready && s.Radio[1].Ready)break;
        } else if(GetLastError()==ERROR_REVISION_MISMATCH) {
            fail("reset-status-abi",ERROR_REVISION_MISMATCH);
        }
        if(GetTickCount64()>=deadline)fail("reset-radio-timeout",WAIT_TIMEOUT);
        Sleep(200);
    }
    mutate("runtime",IOCTL_CEN_CONTROL_RUNTIME_BOOT);
    required_status(&s,"runtime-postcondition");
    if(s.RuntimeStatus || s.RuntimePhase!=9 || !s.RuntimePublished)
        fail("runtime-postcondition",ERROR_INVALID_STATE);
    mutate("expose",IOCTL_CEN_CONTROL_EXPOSE_RADIOS);
    required_status(&s,"expose-postcondition");
    if(s.ExposeStatus || s.ExposedRadios!=3)
        fail("expose-postcondition",ERROR_INVALID_STATE);
    deadline=GetTickCount64()+30000;
    for(;;) {
        static CEN_WIFI_STATUS wifi;DWORD bytes=0;
        HANDLE h=CreateFileW(L"\\\\.\\AppleCentauriWifi",GENERIC_READ,
            FILE_SHARE_READ|FILE_SHARE_WRITE,0,OPEN_EXISTING,0,0);
        if(h!=INVALID_HANDLE_VALUE) {
            BOOL ok=DeviceIoControl(h,IOCTL_CEN_WIFI_STATUS,0,0,&wifi,sizeof(wifi),&bytes,0);
            CloseHandle(h);
            if(ok) {
                if(bytes!=sizeof(wifi)||wifi.Version!=CEN_WIFI_ABI)
                    fail("wifi-status-abi",ERROR_REVISION_MISMATCH);
                if(wifi.Faulted)fail("wifi-fault",(ULONG)wifi.LastStatus);
                if(wifi.Ready && wifi.CountryConfigured) {
                    field("wifi_ready=",wifi.Ready);
                    break;
                }
            }
        }
        if(GetTickCount64()>=deadline)fail("wifi-ready-timeout",WAIT_TIMEOUT);
        Sleep(200);
    }
    text("AURORA_N1_STARTUP_STAGE=bluetooth-ready\r\n");
    deadline=GetTickCount64()+30000;
    for(;;) {
        static WCHAR paths[2048];static BTH_LOCAL_RADIO_INFO info;
        ULONG chars=0;DWORD bytes=0;
        CONFIGRET cr=CM_Get_Device_Interface_List_SizeW(&chars,
            (LPGUID)&GUID_BTHPORT_DEVICE_INTERFACE,0,CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if(cr==CR_SUCCESS && chars>1 && chars<=2048) {
            cr=CM_Get_Device_Interface_ListW((LPGUID)&GUID_BTHPORT_DEVICE_INTERFACE,
                0,paths,2048,CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
            if(cr==CR_SUCCESS && paths[0]) {
                HANDLE h=CreateFileW(paths,GENERIC_READ|GENERIC_WRITE,
                    FILE_SHARE_READ|FILE_SHARE_WRITE,0,OPEN_EXISTING,0,0);
                if(h!=INVALID_HANDLE_VALUE) {
                    BOOL ok=DeviceIoControl(h,IOCTL_BTH_GET_LOCAL_INFO,0,0,
                        &info,sizeof(info),&bytes,0);
                    CloseHandle(h);
                    if(ok && bytes==sizeof(info)) {
                        text("AURORA_N1_STARTUP_RADIOS_READY\r\n");ExitProcess(0);
                    }
                }
            }
        }
        if(GetTickCount64()>=deadline)fail("bluetooth-ready-timeout",WAIT_TIMEOUT);
        Sleep(200);
    }

}
