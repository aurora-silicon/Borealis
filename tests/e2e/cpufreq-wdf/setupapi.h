/* SPDX-License-Identifier: MIT */
#pragma once
#include "windows.h"
#define DIGCF_DEVICEINTERFACE 16
#define DIGCF_PRESENT 2
typedef struct
{
    DWORD cbSize;
    GUID InterfaceClassGuid;
    DWORD Flags;
    uintptr_t Reserved;
} SP_DEVICE_INTERFACE_DATA;
typedef struct
{
    DWORD cbSize;
    wchar_t DevicePath[1];
} SP_DEVICE_INTERFACE_DETAIL_DATA_W, *PSP_DEVICE_INTERFACE_DETAIL_DATA_W;
HDEVINFO SetupDiGetClassDevsW(const GUID *, const wchar_t *, void *, DWORD);
BOOL SetupDiEnumDeviceInterfaces(HDEVINFO, void *, const GUID *, DWORD, SP_DEVICE_INTERFACE_DATA *);
BOOL SetupDiGetDeviceInterfaceDetailW(HDEVINFO, SP_DEVICE_INTERFACE_DATA *,
                                      PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, DWORD *, void *);
BOOL SetupDiDestroyDeviceInfoList(HDEVINFO);
