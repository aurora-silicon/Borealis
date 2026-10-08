/* SPDX-License-Identifier: MIT */
/* Loader diagnostic in this process only; never calls a service entry point. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winstring.h>
#include <roapi.h>
/* The optional dispenser/import arguments are null; no metadata COM objects
 * cross this boundary. This keeps the probe independent of CLR headers. */
typedef HRESULT (WINAPI *GET_METADATA)(HSTRING,void *,HSTRING *,void **,DWORD *);
static void text(const char *s){DWORD n;WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,(DWORD)lstrlenA(s),&n,0);}
static void number(const char *label,ULONGLONG v)
{
    char digits[24];unsigned n=0;text(label);
    do{digits[n++]=(char)('0'+v%10);v/=10;}while(v);
    while(n){char c[2]={digits[--n],0};text(c);}text("\r\n");
}
static DWORD WINAPI deadline(LPVOID unused)
{
    (void)unused;Sleep(15000);text("AURORA_BLUETOOTH_LOADER_PROBE_TIMEOUT\r\n");
    TerminateProcess(GetCurrentProcess(),124);return 124;
}
void mainCRTStartup(void)
{
    static const WCHAR *const paths[]={L"deviceassociation.dll",L"Microsoft.Bluetooth.Service.dll"};
    static const char *const names[]={"deviceassociation.dll","Microsoft.Bluetooth.Service.dll"};
    unsigned i;HANDLE guard=CreateThread(0,0,deadline,0,0,0);
    if(!guard){number("guard_error=",GetLastError());ExitProcess(1);}CloseHandle(guard);
    number("ro_initialize_hresult=",(ULONG)RoInitialize(RO_INIT_MULTITHREADED));
    for(i=0;i<2;i++){
        HMODULE module;DWORD error;
        text("load_library=");text(names[i]);text("\r\n");
        module=LoadLibraryExW(paths[i],0,LOAD_LIBRARY_SEARCH_SYSTEM32);error=module?0:GetLastError();
        number("load_error=",error);
        if(module){
            if(i==1)number("service_ordinal_100_present=",GetProcAddress(module,(LPCSTR)100)!=0);
            FreeLibrary(module);
        }
    }
    {
        static const WCHAR *const classes[]={
            L"Windows.Foundation.Collections.Detail.Vector",
            L"Windows.Foundation.PropertyValue",
            L"Windows.Storage.Streams.Buffer",
            L"Windows.Storage.Streams.DataReader",
            L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisement",
            L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementDataSection",
            L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEManufacturerData",
            L"Windows.Internal.Bluetooth.Broker"
        };
        static const IID iid={0x00000035,0,0,{0xc0,0,0,0,0,0,0,0x46}};
        for(i=0;i<sizeof(classes)/sizeof(classes[0]);i++){
            HSTRING name=0;IUnknown *factory=0;char utf8[512];HRESULT hr;
            int n=WideCharToMultiByte(CP_UTF8,0,classes[i],-1,utf8,sizeof(utf8),0,0);
            if(n>0){text("activation_class=");text(utf8);text("\r\n");}
            hr=WindowsCreateString(classes[i],(UINT32)lstrlenW(classes[i]),&name);
            if(SUCCEEDED(hr))hr=RoGetActivationFactory(name,&iid,(void **)&factory);
            number("activation_hresult=",(ULONG)hr);
            if(factory)factory->lpVtbl->Release(factory);
            if(name)WindowsDeleteString(name);
        }
    }
    {
        HMODULE base=LoadLibraryExW(L"WinTypes.dll",0,LOAD_LIBRARY_SEARCH_SYSTEM32);
        GET_METADATA get=base?(GET_METADATA)GetProcAddress(base,"RoGetMetaDataFile"):0;
        if(get){
            HSTRING name=0,path=0;HRESULT hr;
            const WCHAR type[]=L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementReceivedEventArgs";
            hr=WindowsCreateString(type,(UINT32)lstrlenW(type),&name);
            if(SUCCEEDED(hr))hr=get(name,0,&path,0,0);
            number("bluetooth_metadata_hresult=",(ULONG)hr);
            if(path){
                UINT32 length;const WCHAR *raw=WindowsGetStringRawBuffer(path,&length);char utf8[1024];
                if(length<256){int bytes=WideCharToMultiByte(CP_UTF8,0,raw,(int)length,utf8,sizeof(utf8)-1,0,0);if(bytes>0){utf8[bytes]=0;text("bluetooth_metadata_path=");text(utf8);text("\r\n");}}
                WindowsDeleteString(path);
            }
            if(name)WindowsDeleteString(name);
        }else number("metadata_api_error=",GetLastError());
        if(base)FreeLibrary(base);
    }
    text("AURORA_BLUETOOTH_LOADER_PROBE_DONE_NO_SERVICE_ENTRY_CALLED\r\n");ExitProcess(0);
}
