/* SPDX-License-Identifier: MIT */
/* One administrative disconnect request; no retries or driver restart. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include "../../../drivers/AppleCentauriWifi/CentauriWifiIoctl.h"
static void field(const char *label, DWORD value)
{
    char digits[16]; unsigned count=0; DWORD done;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),label,lstrlenA(label),&done,0);
    do { digits[count++]=(char)('0'+value%10); value/=10; } while(value);
    while(count)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),&digits[--count],1,&done,0);
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),"\r\n",2,&done,0);
}
void mainCRTStartup(void)
{
    DWORD returned=0,error=0; BOOL ok;
    HANDLE device=CreateFileW(L"\\\\.\\AppleCentauriWifi",GENERIC_READ|GENERIC_WRITE,
        0,0,OPEN_EXISTING,0,0);
    if(device==INVALID_HANDLE_VALUE) { field("disconnect_open_error=",GetLastError()); ExitProcess(1); }
    ok=DeviceIoControl(device,IOCTL_CEN_WIFI_DISCONNECT,0,0,0,0,&returned,0);
    if(!ok)error=GetLastError();
    CloseHandle(device);
    field("disconnect_success=",ok); field("disconnect_error=",error);
    ExitProcess(ok?0:2);
}
