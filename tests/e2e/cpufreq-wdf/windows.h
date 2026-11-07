/* SPDX-License-Identifier: MIT — native client service substitution. */
#pragma once
#include "ntddk.h"
#include <setjmp.h>
#include <stdlib.h>
typedef ULONG DWORD, UINT;
typedef int BOOL;
typedef void *HANDLE, *HDEVINFO;
#define INVALID_HANDLE_VALUE ((void *)(intptr_t)-1)
#define STD_OUTPUT_HANDLE ((DWORD) - 11)
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INVALID_DATA 13
#define ERROR_DUP_NAME 52
#define ERROR_NO_MORE_ITEMS 259
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_ACCESS_DENIED 5
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_SHARE_READ 1
#define FILE_SHARE_WRITE 2
#define OPEN_EXISTING 3
HANDLE GetStdHandle(DWORD);
BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
DWORD GetLastError(void);
const wchar_t *GetCommandLineW(void);
HANDLE CreateFileW(const wchar_t *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
BOOL DeviceIoControl(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *);
BOOL CloseHandle(HANDLE);
void *LocalFree(void *);
_Noreturn void ExitProcess(UINT);

UINT GetSystemFirmwareTable(DWORD, DWORD, void *, DWORD);
