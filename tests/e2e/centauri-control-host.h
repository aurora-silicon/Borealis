/* SPDX-License-Identifier: MIT */
#ifndef CENTAURI_CONTROL_HOST_H
#define CENTAURI_CONTROL_HOST_H
#include <stdint.h>
#include <stddef.h>
#include <wchar.h>
#include <string.h>
typedef void VOID, *PVOID, *HANDLE, *BCRYPT_ALG_HANDLE;
typedef uint8_t UCHAR; typedef char CHAR; typedef uint16_t USHORT;
typedef uint32_t ULONG, DWORD; typedef int32_t LONG, NTSTATUS; typedef int BOOL;
typedef wchar_t WCHAR;
#define TRUE 1
#define FALSE 0
#define WINAPI
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define STD_INPUT_HANDLE ((DWORD)-10)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define ENABLE_LINE_INPUT 2
#define ENABLE_ECHO_INPUT 4
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define OPEN_EXISTING 3
#define FILE_ATTRIBUTE_NORMAL 0x80
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define FILE_DEVICE_UNKNOWN 0x22
#define METHOD_BUFFERED 0
#define FILE_READ_ACCESS 1
#define FILE_WRITE_ACCESS 2
#define CTL_CODE(d,f,m,a) (((d)<<16)|((a)<<14)|((f)<<2)|(m))
#define BCRYPT_SHA1_ALGORITHM L"SHA1"
#define BCRYPT_ALG_HANDLE_HMAC_FLAG 8
#define ZeroMemory(p,n) memset(p,0,n)
#define CopyMemory(d,s,n) memcpy(d,s,n)
void *SecureZeroMemory(void *,size_t);
HANDLE GetStdHandle(DWORD);
DWORD GetLastError(void);
BOOL WriteFile(HANDLE,const void *,DWORD,DWORD *,void *);
BOOL GetConsoleMode(HANDLE,DWORD *);
BOOL SetConsoleMode(HANDLE,DWORD);
BOOL ReadConsoleW(HANDLE,void *,DWORD,DWORD *,void *);
BOOL SetConsoleCtrlHandler(BOOL (*)(DWORD),BOOL);
LONG InterlockedExchange(volatile LONG *,LONG);
HANDLE CreateFileW(const WCHAR *,DWORD,DWORD,void *,DWORD,DWORD,HANDLE);
BOOL CloseHandle(HANDLE);
BOOL DeviceIoControl(HANDLE,DWORD,void *,DWORD,void *,DWORD,DWORD *,void *);
int lstrcmpA(const char *,const char *);
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *,const WCHAR *,const WCHAR *,ULONG);
NTSTATUS BCryptDeriveKeyPBKDF2(BCRYPT_ALG_HANDLE,UCHAR *,ULONG,UCHAR *,ULONG,uint64_t,UCHAR *,ULONG,ULONG);
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE,ULONG);
#endif
