/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Minimal read-only kernel-module base probe for ARM64 bring-up. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>

typedef LONG NTSTATUS;

typedef struct _AGXW_SYSTEM_MODULE_ENTRY {
    HANDLE Section;
    PVOID MappedBase;
    PVOID ImageBase;
    ULONG ImageSize;
    ULONG Flags;
    USHORT LoadOrderIndex;
    USHORT InitOrderIndex;
    USHORT LoadCount;
    USHORT OffsetToFileName;
    UCHAR FullPathName[256];
} AGXW_SYSTEM_MODULE_ENTRY;

typedef struct _AGXW_SYSTEM_MODULES {
    ULONG Count;
    ULONG Reserved;
    AGXW_SYSTEM_MODULE_ENTRY Modules[1];
} AGXW_SYSTEM_MODULES;

typedef NTSTATUS(NTAPI *AGXW_NT_QUERY_SYSTEM_INFORMATION)(
    ULONG InformationClass,
    PVOID Buffer,
    ULONG BufferLength,
    PULONG ReturnLength);

int main(void)
{
    AGXW_NT_QUERY_SYSTEM_INFORMATION query;
    AGXW_SYSTEM_MODULES *modules;
    HMODULE ntdll;
    ULONG size = 0;
    NTSTATUS status;
    ULONG i;

    ntdll = GetModuleHandleW(L"ntdll.dll");
    query = ntdll != NULL
        ? (AGXW_NT_QUERY_SYSTEM_INFORMATION)(ULONG_PTR)GetProcAddress(
              ntdll, "NtQuerySystemInformation")
        : NULL;
    if (query == NULL)
        return 2;

    status = query(11u, NULL, 0u, &size);
    if (size == 0u)
        return (int)(ULONG)status;
    modules = (AGXW_SYSTEM_MODULES *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, size);
    if (modules == NULL)
        return 3;
    status = query(11u, modules, size, &size);
    if (status < 0) {
        HeapFree(GetProcessHeap(), 0, modules);
        return (int)(ULONG)status;
    }

    for (i = 0u; i < modules->Count; ++i) {
        const AGXW_SYSTEM_MODULE_ENTRY *entry = &modules->Modules[i];
        const char *name = (const char *)entry->FullPathName +
                           entry->OffsetToFileName;

        printf("0x%016llx 0x%08lx %s\n",
               (unsigned long long)(ULONG_PTR)entry->ImageBase,
               entry->ImageSize, name);
    }
    HeapFree(GetProcessHeap(), 0, modules);
    return 0;
}
