/* SPDX-License-Identifier: MIT */
/* Small serial-friendly status/scan utility without a C runtime dependency.
 * Deliberately accepts no credentials on its command line. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include "CentauriWifiIoctl.h"
static void text(const char *s) {DWORD n;WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),s,lstrlenA(s),&n,0);}
static void number(ULONGLONG v) {char s[32];unsigned n=0;do{s[n++]=(char)('0'+v%10);v/=10;}while(v);while(n){char c[2]={s[--n],0};text(c);}}
static void field(const char *s,ULONGLONG v) {text(s);number(v);text("\r\n");}
static void hex(UCHAR value) {static const char digits[]="0123456789abcdef";char s[3]={digits[value>>4],digits[value&15],0};text(s);}
void mainCRTStartup(void)
{
    static CEN_WIFI_STATUS status;
    DWORD size=0;
    HANDLE h=CreateFileW(L"\\\\.\\AppleCentauriWifi",GENERIC_READ|GENERIC_WRITE,0,0,OPEN_EXISTING,0,0);
    if(h==INVALID_HANDLE_VALUE){field("wifi_open_error=",GetLastError());ExitProcess(1);}
#ifdef CEN_RUN_WIFI_SCAN
    static CEN_WIFI_SCAN_RESULT scan;
    text("AURORA_N1_WIFI_SCAN_BEGIN\r\n");
    if(!DeviceIoControl(h,IOCTL_CEN_WIFI_SCAN,0,0,&scan,sizeof(scan),&size,0)){
        field("wifi_scan_error=",GetLastError());CloseHandle(h);ExitProcess(2);
    }
    if(size!=sizeof(scan)||scan.Version!=CEN_WIFI_ABI||scan.Count>CEN_BSS_LIMIT){text("scan ABI mismatch\r\n");CloseHandle(h);ExitProcess(3);}
    field("bss_count=",scan.Count);
    for(ULONG i=0;i<scan.Count;i++){
        CEN_WIFI_BSS *b=&scan.Entries[i];
        if(b->SsidLength>sizeof(b->Ssid)){CloseHandle(h);ExitProcess(4);}
        field("bss_index=",i);text("bssid=");for(ULONG j=0;j<6;j++){if(j)text(":");hex(b->Bssid[j]);}text("\r\nssid=");
        for(ULONG j=0;j<b->SsidLength;j++){
            UCHAR c=b->Ssid[j];if(c>=32&&c<127&&c!='\\'){char one[2]={(char)c,0};text(one);}else{text("\\x");hex(c);}
        }
        text("\r\n");field("channel=",b->Channel);field("band=",b->Band);field("wpa2_ccmp=",b->Wpa2Ccmp);
    }
#else
    /* Keep hex available in both variants for the country bytes. */
#endif
    if(!DeviceIoControl(h,IOCTL_CEN_WIFI_STATUS,0,0,&status,sizeof(status),&size,0)){
        field("wifi_status_error=",GetLastError());CloseHandle(h);ExitProcess(5);
    }
    {
        CEN_WIFI_DIAGNOSTIC d;DWORD got=0;
        if(DeviceIoControl(h,IOCTL_CEN_WIFI_DIAGNOSTIC,0,0,&d,sizeof(d),&got,0) && got==sizeof(d) && d.Version==1) {
            field("init_phase=",d.InitPhase);field("last_command=",d.LastCommand);
            field("main_head=",d.MainHead);field("main_tag=",d.MainTag);
            field("command_head=",d.CommandHead);field("command_sequence=",d.Sequence);
            field("reply_command=",d.ReplyCommand);field("reply_status=",d.ReplyStatus);
            field("reply_sequence=",d.ReplySequence);field("data_ready=",d.DataReady);
        } else field("wifi_diagnostic_error=",GetLastError());
    }
    {
        CEN_WIFI_PROGRESS p;DWORD got=0;
        if(DeviceIoControl(h,IOCTL_CEN_WIFI_PROGRESS,0,0,&p,sizeof(p),&got,0) && got==sizeof(p) && p.Version==1) {
            field("poll_calls=",p.PollCalls);field("control_reposted=",p.ControlReposted);
            field("data_rx_reposted=",p.DataRxReposted);field("control_doorbells=",p.ControlDoorbells);
            field("data_rx_doorbells=",p.DataRxDoorbells);field("data_tx_doorbells=",p.DataTxDoorbells);
            field("first_fault_poll=",p.FirstFaultPoll);field("first_fault_age_ms=",p.FirstFaultAgeMs);
        } else field("wifi_progress_error=",GetLastError());
    }
    {
        CEN_WIFI_FILTER_INFO f;DWORD got=0;
        if(DeviceIoControl(h,IOCTL_CEN_WIFI_FILTER_INFO,0,0,&f,sizeof(f),&got,0) && got==sizeof(f) && f.Version==1) {
            field("packet_filter=",f.PacketFilter);field("filter_changes=",f.Changes);
            field("multicast_count=",f.MulticastCount);
        } else field("wifi_filter_info_error=",GetLastError());
    }
    {
        CEN_WIFI_SESSION_INFO s;DWORD got=0;
        if(DeviceIoControl(h,IOCTL_CEN_WIFI_SESSION_INFO,0,0,&s,sizeof(s),&got,0) && got==sizeof(s) && s.Version==1) {
            field("link_generation=",s.Generation);field("used_session=",s.UsedSession);
            field("disconnect_pending=",s.DisconnectPending);field("disconnect_events=",s.DisconnectEvents);
            field("disconnect_count=",s.DisconnectCount);field("outstanding_tx=",s.OutstandingTx);
            field("reply_wire_command=",s.ReplyWireCommand);field("last_disconnect_status=",(ULONG)s.LastDisconnectStatus);
        } else field("wifi_session_info_error=",GetLastError());
    }
    CloseHandle(h);
    if(size!=sizeof(status)||status.Version!=CEN_WIFI_ABI){text("status ABI mismatch\r\n");ExitProcess(6);}
    field("ready=",status.Ready);field("connected=",status.Connected);field("faulted=",status.Faulted);field("last_status=",(ULONG)status.LastStatus);
    field("tx_submitted=",status.TxSubmitted);field("tx_completed=",status.TxCompleted);field("tx_failed=",status.TxFailed);
    field("rx_delivered=",status.RxDelivered);field("rx_dropped=",status.RxDropped);
    field("country_configured=",status.CountryConfigured);text("country_hex=");hex(status.Country[0]);hex(status.Country[1]);text("\r\nAURORA_N1_WIFI_STATUS_DONE\r\n");
    ExitProcess(status.Faulted?7:0);
}
