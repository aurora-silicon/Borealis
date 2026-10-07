/* SPDX-License-Identifier: MIT */
/* Classic discovery through the inbox API. Does not pair or connect. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bthsdpdef.h>
#include <bluetoothapis.h>

typedef HBLUETOOTH_DEVICE_FIND (WINAPI *FIND_FIRST)(const BLUETOOTH_DEVICE_SEARCH_PARAMS *,BLUETOOTH_DEVICE_INFO *);
typedef BOOL (WINAPI *FIND_NEXT)(HBLUETOOTH_DEVICE_FIND,BLUETOOTH_DEVICE_INFO *);
typedef BOOL (WINAPI *FIND_CLOSE)(HBLUETOOTH_DEVICE_FIND);
static void text(const char *s){DWORD n;WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,(DWORD)lstrlenA(s),&n,0);}
static void number(const char *label,ULONGLONG v)
{
    char digits[24];unsigned n=0;text(label);
    do{digits[n++]=(char)('0'+v%10);v/=10;}while(v);
    while(n){char c[2]={digits[--n],0};text(c);}text("\r\n");
}
void mainCRTStartup(void)
{
    static BLUETOOTH_DEVICE_SEARCH_PARAMS search;
    static BLUETOOTH_DEVICE_INFO info;
    static char name[1024];
    HMODULE module=LoadLibraryExW(L"BluetoothApis.dll",0,LOAD_LIBRARY_SEARCH_SYSTEM32);
    FIND_FIRST first;FIND_NEXT next;FIND_CLOSE close;
    HBLUETOOTH_DEVICE_FIND find;DWORD error=0,count=0;ULONGLONG started;
    if(!module)module=LoadLibraryExW(L"bthprops.cpl",0,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!module){number("bluetooth_api_load_error=",GetLastError());ExitProcess(1);}
    first=(FIND_FIRST)GetProcAddress(module,"BluetoothFindFirstDevice");
    next=(FIND_NEXT)GetProcAddress(module,"BluetoothFindNextDevice");
    close=(FIND_CLOSE)GetProcAddress(module,"BluetoothFindDeviceClose");
    if(!first||!next||!close){number("bluetooth_api_export_error=",GetLastError());FreeLibrary(module);ExitProcess(2);}
    search.dwSize=sizeof(search);search.fReturnAuthenticated=TRUE;
    search.fReturnRemembered=TRUE;search.fReturnUnknown=TRUE;
    search.fReturnConnected=TRUE;search.fIssueInquiry=TRUE;
    search.cTimeoutMultiplier=4;info.dwSize=sizeof(info);
    text("classic_inquiry_requested=1\r\n");started=GetTickCount64();
    find=first(&search,&info);
    if(!find)error=GetLastError();
    else {
        do {
            number("device_index=",count++);number("address=",info.Address.ullLong);
            number("class_of_device=",info.ulClassofDevice);
            number("connected=",info.fConnected);number("authenticated=",info.fAuthenticated);
            number("remembered=",info.fRemembered);
            if(WideCharToMultiByte(CP_UTF8,0,info.szName,-1,name,sizeof(name),0,0)>0){text("name=");text(name);text("\r\n");}
            if(count>=64)break;
            info.dwSize=sizeof(info);
            if(!next(find,&info)){error=GetLastError();break;}
        }while(TRUE);
        close(find);
    }
    number("classic_scan_elapsed_ms=",GetTickCount64()-started);
    number("classic_device_count=",count);number("classic_scan_error=",error);
    FreeLibrary(module);
    if(error && error!=ERROR_NO_MORE_ITEMS)ExitProcess(3);
    text("AURORA_CLASSIC_SCAN_FINISHED_NOT_PAIRING_QUALIFICATION\r\n");ExitProcess(0);
}
