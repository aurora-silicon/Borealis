/* SPDX-License-Identifier: MIT */
/* Passive WinRT advertisement observation; never pairs or connects. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.devices.bluetooth.advertisement.h>
#if BLUETOOTH_SCAN_WAIT_TRACE
#include <TlHelp32.h>
#endif
using namespace ABI::Windows::Devices::Bluetooth::Advertisement;
using ABI::Windows::Foundation::ITypedEventHandler;
using ReceivedDelegate=ITypedEventHandler<BluetoothLEAdvertisementWatcher*,BluetoothLEAdvertisementReceivedEventArgs*>;
using StoppedDelegate=ITypedEventHandler<BluetoothLEAdvertisementWatcher*,BluetoothLEAdvertisementWatcherStoppedEventArgs*>;
static SRWLOCK outputLock=SRWLOCK_INIT;
static volatile LONG reports=0,stopError=0,callbackCalls=0,callbackError=0;
static void text(const char *s){DWORD n;WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,(DWORD)lstrlenA(s),&n,nullptr);}
static void field(const char *label,ULONGLONG v)
{
    char digits[24];unsigned n=0;text(label);
    do{digits[n++]=(char)('0'+v%10);v/=10;}while(v);
    while(n){char c[2]={digits[--n],0};text(c);}text("\r\n");
}
#if BLUETOOTH_SCAN_WAIT_TRACE
static HANDLE mainThread;
static ULONG_PTR stackLow,stackHigh;
static void modules(void)
{
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPMODULE,GetCurrentProcessId());
    MODULEENTRY32W m;m.dwSize=sizeof(m);
    if(snap==INVALID_HANDLE_VALUE){field("module_snapshot_error=",GetLastError());return;}
    if(Module32FirstW(snap,&m))do{
        char name[512];int n=WideCharToMultiByte(CP_UTF8,0,m.szModule,-1,name,sizeof(name),nullptr,nullptr);
        if(n>0){text("module_name=");text(name);text("\r\n");}
        field("module_base=",(ULONG_PTR)m.modBaseAddr);field("module_size=",m.modBaseSize);
    }while(Module32NextW(snap,&m));
    CloseHandle(snap);
}
static void waitContext(void)
{
    CONTEXT c;c.ContextFlags=CONTEXT_FULL;
    if(SuspendThread(mainThread)==(DWORD)-1){field("wait_suspend_error=",GetLastError());return;}
    BOOL got=GetThreadContext(mainThread,&c);DWORD error=got?0:GetLastError();
    /* Resume before any output or stack reads; never hold a suspended thread
     * while taking loader locks. The bounded frame-pointer walk is a snapshot,
     * not a guaranteed unwind, and only reads this probe's own stack. */
    DWORD resumed=ResumeThread(mainThread);
    if(!got){field("wait_context_error=",error);return;}
    field("wait_resume_result=",resumed);field("wait_pc=",c.Pc);
    field("wait_lr=",c.Lr);field("wait_sp=",c.Sp);field("wait_fp=",c.Fp);
    ULONG_PTR fp=c.Fp;
    for(unsigned i=0;i<24 && fp>=c.Sp && fp>=stackLow && fp<=stackHigh-16 && !(fp&15);++i){
        ULONGLONG record[2];SIZE_T bytes=0;
        if(!ReadProcessMemory(GetCurrentProcess(),(LPCVOID)fp,record,sizeof(record),&bytes)||bytes!=sizeof(record))break;
        field("wait_frame_lr=",record[1]);
        if(record[0]<=fp)break;fp=(ULONG_PTR)record[0];
    }
}
#endif
static DWORD WINAPI deadline(LPVOID)
{
#if BLUETOOTH_SCAN_WAIT_TRACE
    Sleep(15000);waitContext();Sleep(30000);
#else
    Sleep(45000);
#endif
    text("AURORA_BLE_PROBE_PROCESS_TIMEOUT\r\n");
    /* This process is the diagnostic only; skip DLL detach on a blocked API. */
    TerminateProcess(GetCurrentProcess(),124);return 124;
}
static void step(const char *name)
{
    AcquireSRWLockExclusive(&outputLock);
    text("ble_enter=");text(name);text("\r\n");
    ReleaseSRWLockExclusive(&outputLock);
}
static bool equal(REFIID a,REFIID b)
{
    const BYTE *x=reinterpret_cast<const BYTE *>(&a),*y=reinterpret_cast<const BYTE *>(&b);
    for(unsigned i=0;i<sizeof(GUID);++i)if(x[i]!=y[i])return false;
    return true;
}
template<class Interface> class DelegateBase:public Interface
{
    volatile LONG refs=1;
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void **out) override
    {
        if(!out)return E_POINTER;*out=nullptr;
        if(equal(iid,__uuidof(IUnknown))||equal(iid,__uuidof(Interface))||equal(iid,__uuidof(IAgileObject))) {
            *out=static_cast<Interface *>(this);AddRef();return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override{return (ULONG)InterlockedIncrement(&refs);}
    ULONG STDMETHODCALLTYPE Release() override{return (ULONG)InterlockedDecrement(&refs);}
    /* Stack-owned until ExitProcess; registration is removed before exit. */
};
class Received:public DelegateBase<ReceivedDelegate>
{
public:
    HRESULT STDMETHODCALLTYPE Invoke(IBluetoothLEAdvertisementWatcher *,IBluetoothLEAdvertisementReceivedEventArgs *args) override
    {
        UINT64 address=0;INT16 rssi=0;
        InterlockedIncrement(&callbackCalls);
        HRESULT hr=args->get_BluetoothAddress(&address);
        if(FAILED(hr)){InterlockedCompareExchange(&callbackError,(LONG)hr,0);return hr;}
        hr=args->get_RawSignalStrengthInDBm(&rssi);
        if(FAILED(hr)){InterlockedCompareExchange(&callbackError,(LONG)hr,0);return hr;}
        char localName[1024];localName[0]=0;
        IBluetoothLEAdvertisement *advertisement=nullptr;HSTRING name=nullptr;
        if(SUCCEEDED(args->get_Advertisement(&advertisement)) && advertisement) {
            if(SUCCEEDED(advertisement->get_LocalName(&name))) {
                UINT32 chars=0;const WCHAR *raw=WindowsGetStringRawBuffer(name,&chars);
                if(chars && chars<=255) {
                    int bytes=WideCharToMultiByte(CP_UTF8,0,raw,(int)chars,
                        localName,sizeof(localName)-1,nullptr,nullptr);
                    localName[bytes>0 && bytes<(int)sizeof(localName)?bytes:0]=0;
                }
                WindowsDeleteString(name);
            }
            advertisement->Release();
        }
        LONG index=InterlockedIncrement(&reports);
        if(index<=64) {
            AcquireSRWLockExclusive(&outputLock);
            field("ble_report_index=",(ULONG)index);field("ble_address=",address);
            if(localName[0]){text("ble_name=");text(localName);text("\r\n");}
            text("ble_rssi_dbm=");if(rssi<0)text("-");field("",(ULONGLONG)(rssi<0?-rssi:rssi));
            ReleaseSRWLockExclusive(&outputLock);
        }
        return S_OK;
    }
};
class Stopped:public DelegateBase<StoppedDelegate>
{
public:
    HRESULT STDMETHODCALLTYPE Invoke(IBluetoothLEAdvertisementWatcher *,IBluetoothLEAdvertisementWatcherStoppedEventArgs *args) override
    {
        ABI::Windows::Devices::Bluetooth::BluetoothError error;
        HRESULT hr=args->get_Error(&error);
        InterlockedExchange(&stopError,FAILED(hr)?(LONG)hr:(LONG)error);return hr;
    }
};
extern "C" void mainCRTStartup(void)
{
#if BLUETOOTH_SCAN_WAIT_TRACE
    GetCurrentThreadStackLimits(&stackLow,&stackHigh);
    mainThread=OpenThread(THREAD_SUSPEND_RESUME|THREAD_GET_CONTEXT,FALSE,GetCurrentThreadId());
    if(!mainThread){field("main_thread_open_error=",GetLastError());ExitProcess(1);}
#endif
    HANDLE guard=CreateThread(nullptr,0,deadline,nullptr,0,nullptr);
    if(!guard){field("deadline_thread_error=",GetLastError());ExitProcess(1);}
    CloseHandle(guard);
    const WCHAR cls[]=L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementWatcher";
    HRESULT hr=RoInitialize(RO_INIT_MULTITHREADED);HSTRING name=nullptr;
    IInspectable *object=nullptr;IBluetoothLEAdvertisementWatcher *watcher=nullptr;
    Received received;Stopped stopped;EventRegistrationToken rx={},stop={};
    bool rxAdded=false,stopAdded=false,started=false,activeSeen=false;
    const char *operation="put_ScanningMode";
    BluetoothLEAdvertisementWatcherStatus status=BluetoothLEAdvertisementWatcherStatus_Created;
    if(FAILED(hr)){field("ro_initialize_error=",(ULONG)hr);ExitProcess(1);}
    hr=WindowsCreateString(cls,(UINT32)lstrlenW(cls),&name);
    if(SUCCEEDED(hr)){step("RoActivateInstance");hr=RoActivateInstance(name,&object);}
    if(SUCCEEDED(hr))hr=object->QueryInterface(__uuidof(IBluetoothLEAdvertisementWatcher),reinterpret_cast<void **>(&watcher));
    if(object)object->Release();if(name)WindowsDeleteString(name);
    if(FAILED(hr)){field("ble_activation_error=",(ULONG)hr);RoUninitialize();ExitProcess(2);}
    step(operation);hr=watcher->put_ScanningMode(BluetoothLEScanningMode_Passive);
#if BLUETOOTH_SCAN_EXTENDED
    if(SUCCEEDED(hr)){
        IBluetoothLEAdvertisementWatcher2 *extended=nullptr;
        operation="put_AllowExtendedAdvertisements";step(operation);
        hr=watcher->QueryInterface(__uuidof(IBluetoothLEAdvertisementWatcher2),reinterpret_cast<void **>(&extended));
        if(SUCCEEDED(hr)){hr=extended->put_AllowExtendedAdvertisements(true);extended->Release();}
    }
#endif
    if(SUCCEEDED(hr)){operation="add_Received";step(operation);hr=watcher->add_Received(&received,&rx);rxAdded=SUCCEEDED(hr);}
    if(SUCCEEDED(hr)){operation="add_Stopped";step(operation);hr=watcher->add_Stopped(&stopped,&stop);stopAdded=SUCCEEDED(hr);}
    if(SUCCEEDED(hr)){
#if BLUETOOTH_SCAN_WAIT_TRACE
        modules();
#endif
        operation="Start";step(operation);hr=watcher->Start();started=SUCCEEDED(hr);
    }
    if(started) {
        text("ble_passive_scan_requested=1\r\n");
        ULONGLONG deadline=GetTickCount64()+10000;
        do {
            operation="get_Status";hr=watcher->get_Status(&status);
            if(FAILED(hr)||status==BluetoothLEAdvertisementWatcherStatus_Aborted)break;
            if(status==BluetoothLEAdvertisementWatcherStatus_Started)activeSeen=true;
            Sleep(200);
        }while(GetTickCount64()<deadline);
        HRESULT stopHr=watcher->Stop();if(SUCCEEDED(hr)&&FAILED(stopHr)){operation="Stop";hr=stopHr;}
    }
    if(rxAdded)watcher->remove_Received(rx);
    if(stopAdded)watcher->remove_Stopped(stop);
    watcher->Release();
    AcquireSRWLockExclusive(&outputLock);
    text("ble_last_operation=");text(operation);text("\r\n");
    field("ble_scan_hresult=",(ULONG)hr);field("ble_last_status=",(ULONG)status);
    field("ble_stop_error=",(ULONG)InterlockedCompareExchange(&stopError,0,0));
    field("ble_reports=",(ULONG)InterlockedCompareExchange(&reports,0,0));
    field("ble_callback_calls=",(ULONG)InterlockedCompareExchange(&callbackCalls,0,0));
    field("ble_callback_error=",(ULONG)InterlockedCompareExchange(&callbackError,0,0));
    ReleaseSRWLockExclusive(&outputLock);
    RoUninitialize();
    if(FAILED(hr)||!activeSeen||status==BluetoothLEAdvertisementWatcherStatus_Aborted||stopError)ExitProcess(3);
    text("AURORA_BLE_OBSERVATION_FINISHED_NOT_PAIRING_QUALIFICATION\r\n");ExitProcess(0);
}
