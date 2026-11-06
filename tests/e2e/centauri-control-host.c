/* SPDX-License-Identifier: MIT */
#include "centauri-control-host.h"
#include "../../drivers/AppleCentauriWifi/CentauriWifiIoctl.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
int CentauriControlMain(int,char **);
static const char *scenario;
static char output[16384]; static size_t output_size;
static unsigned opens,closes,scans,connects,derives,reads,zero_requests,zero_passwords;
static DWORD mode=ENABLE_LINE_INPUT|ENABLE_ECHO_INPUT;
static BOOL (*handler)(DWORD);
static int is(const char *s){return strcmp(scenario,s)==0;}
HANDLE GetStdHandle(DWORD id){return (HANDLE)(uintptr_t)id;}
DWORD GetLastError(void){return 5;}
BOOL WriteFile(HANDLE h,const void *data,DWORD size,DWORD *written,void *overlapped){
 (void)h;assert(!overlapped);if(is("output-failure"))return FALSE;
 if(is("partial-output")&&size>3)size=3;
 assert(output_size+size<sizeof(output));memcpy(output+output_size,data,size);output_size+=size;*written=size;return TRUE;
}
BOOL GetConsoleMode(HANDLE h,DWORD *value){(void)h;if(is("noninteractive"))return FALSE;*value=mode;return TRUE;}
BOOL SetConsoleMode(HANDLE h,DWORD value){(void)h;if(is("echo-failure")&&!(value&ENABLE_ECHO_INPUT))return FALSE;mode=value;return TRUE;}
BOOL SetConsoleCtrlHandler(BOOL (*fn)(DWORD),BOOL add){if(add)handler=fn;else{assert(handler==fn);handler=NULL;}return TRUE;}
LONG InterlockedExchange(volatile LONG *p,LONG value){LONG old=*p;*p=value;return old;}
BOOL ReadConsoleW(HANDLE h,void *buffer,DWORD cap,DWORD *length,void *reserved){
 const WCHAR *s=reads++?L"testSecret9\r\n":L"0\r\n";(void)h;assert(!reserved);
 if(reads==1&&is("invalid-selection"))s=L"-1\r\n";
 if(reads==2){assert(!(mode&ENABLE_ECHO_INPUT));if(is("short-password"))s=L"short\r\n";
  if(is("interrupted")){assert(handler);assert(!handler(0));return FALSE;}}
 *length=(DWORD)wcslen(s);assert(*length<cap);memcpy(buffer,s,*length*sizeof(WCHAR));return TRUE;
}
HANDLE CreateFileW(const WCHAR *name,DWORD access,DWORD sharing,void *sa,DWORD creation,DWORD attr,HANDLE templ){
 assert(!wcscmp(name,L"\\\\.\\AppleCentauriWifi"));assert(access==(GENERIC_READ|GENERIC_WRITE));
 assert(!sharing&&!sa&&creation==OPEN_EXISTING&&attr==FILE_ATTRIBUTE_NORMAL&&!templ);opens++;
 return is("open-failure")?INVALID_HANDLE_VALUE:(HANDLE)1;
}
BOOL CloseHandle(HANDLE h){assert(h==(HANDLE)1);closes++;return TRUE;}
int lstrcmpA(const char *a,const char *b){return strcmp(a,b);}
BOOL DeviceIoControl(HANDLE h,DWORD code,void *in,DWORD inlen,void *out,DWORD outlen,DWORD *returned,void *overlapped){
 assert(h==(HANDLE)1&&!overlapped);*returned=outlen;
 if(code==IOCTL_CEN_WIFI_SCAN){
  CEN_WIFI_SCAN_RESULT *s=out;assert(!in&&!inlen&&outlen==sizeof(*s));scans++;
  memset(s,0,sizeof(*s));s->Version=is("wrong-abi")?2:1;s->Count=is("bad-count")?65:1;
  s->Entries[0].SsidLength=is("bad-ssid")?33:7;memcpy(s->Entries[0].Ssid,"TestNet",7);
  memcpy(s->Entries[0].Bssid,"\x02\x11\x22\x33\x44\x55",6);s->Entries[0].Channel=6;
  s->Entries[0].Wpa2Ccmp=!is("unsupported-security");s->Entries[0].Rssi=-42;
  if(is("short-reply"))*returned=1;return TRUE;
 }
 if(code==IOCTL_CEN_WIFI_CONNECT){
  CEN_WIFI_CONNECT *r=in;assert(inlen==sizeof(*r)&&!out&&!outlen);
  assert(r->Version==1&&r->SsidLength==7&&!memcmp(r->Ssid,"TestNet",7));
  assert(!memcmp(r->Bssid,"\x02\x11\x22\x33\x44\x55",6));
  assert(r->PassphraseLength==11&&!memcmp(r->Passphrase,"testSecret9",11));
  for(unsigned i=0;i<32;i++)assert(r->Pmk[i]==0xa5);
  connects++;return !is("connect-failure");
 }
 if(code==IOCTL_CEN_WIFI_STATUS){CEN_WIFI_STATUS *s=out;assert(outlen==sizeof(*s));memset(s,0,sizeof(*s));s->Version=1;s->Ready=1;return TRUE;}
 assert(code==IOCTL_CEN_WIFI_DISCONNECT);assert(!inlen&&!outlen);return TRUE;
}
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *h,const WCHAR *name,const WCHAR *provider,ULONG flags){
 assert(!wcscmp(name,L"SHA1")&&!provider&&flags==8);*h=(HANDLE)2;return 0;
}
NTSTATUS BCryptDeriveKeyPBKDF2(BCRYPT_ALG_HANDLE h,UCHAR *password,ULONG length,UCHAR *salt,ULONG slen,uint64_t rounds,UCHAR *key,ULONG size,ULONG flags){
 assert(h==(HANDLE)2&&length==11&&!memcmp(password,"testSecret9",11)&&slen==7&&!memcmp(salt,"TestNet",7));
 assert(rounds==4096&&size==32&&!flags);derives++;if(is("crypto-failure"))return -1;memset(key,0xa5,size);return 0;
}
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE h,ULONG flags){assert(h==(HANDLE)2&&!flags);return 0;}
void *SecureZeroMemory(void *data,size_t size){
 if(size==sizeof(CEN_WIFI_CONNECT))zero_requests++;
 if(size==128*sizeof(WCHAR))zero_passwords++;
 volatile unsigned char *p=data;for(size_t i=0;i<size;i++)p[i]=0;
 for(size_t i=0;i<size;i++)assert(!p[i]);return data;
}
int main(int argc,char **argv){
 assert(argc==2);scenario=argv[1];char *args[]={"CentauriWifiControl","connect",NULL};
 if(is("invalid-action"))args[1]="invalid";if(is("status"))args[1]="status";if(is("disconnect"))args[1]="disconnect";
 int status=CentauriControlMain(2,args);
 int success=is("connect")||is("partial-output")||is("status")||is("disconnect");
 assert((status==0)==success);assert(mode==(ENABLE_LINE_INPUT|ENABLE_ECHO_INPUT)&&!handler);
 assert(!strstr(output,"testSecret9"));
 if(is("invalid-action"))assert(!opens);else assert(opens==1&&closes==(unsigned)!is("open-failure"));
 if(is("connect")||is("partial-output")||is("connect-failure"))assert(connects==1&&derives==1&&zero_requests==1&&zero_passwords==1);
 else assert(!connects);
 if(is("crypto-failure"))assert(derives==1&&zero_requests==1&&zero_passwords==1);
 if(is("short-password")||is("interrupted")||is("echo-failure"))assert(!derives&&zero_requests==1&&zero_passwords==1);
 printf("PASS %s exit=%d scans=%u connects=%u derives=%u cleared=%u\n",scenario,status,scans,connects,derives,zero_requests);
 return 0;
}
