/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Bounded display-topology activation probe for ARM64 WDDM bring-up. */
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

static void write_line(const char *text)
{
    DWORD written;
    HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE file;

    if (handle != NULL && handle != INVALID_HANDLE_VALUE) {
        (void)WriteFile(handle, text, lstrlenA(text), &written, NULL);
    }
    file = CreateFileA("C:\\NTASI\\agxw-display-config-apply.txt",
                       GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        (void)WriteFile(file, text, lstrlenA(text), &written, NULL);
        (void)FlushFileBuffers(file);
        (void)CloseHandle(file);
    }
}

void mainCRTStartup(void)
{
    const UINT32 flags = SDC_APPLY | SDC_TOPOLOGY_INTERNAL;
    const UINT32 fallback_flags = flags | SDC_ALLOW_CHANGES;
    UINT32 paths = 0;
    UINT32 modes = 0;
    LONG apply_status;
    LONG fallback_status;
    LONG query_status;
    char line[256];

    apply_status = SetDisplayConfig(0, NULL, 0, NULL, flags);
    fallback_status = apply_status == ERROR_SUCCESS
                          ? ERROR_SUCCESS
                          : SetDisplayConfig(0, NULL, 0, NULL,
                                             fallback_flags);
    query_status = GetDisplayConfigBufferSizes(QDC_ALL_PATHS,
                                               &paths, &modes);
    wsprintfA(line,
              "SET_INTERNAL flags=0x%08lx rc=%ld fallback=0x%08lx/%ld; "
              "ALL_PATHS rc=%ld "
              "paths=%lu modes=%lu\r\n",
              flags, apply_status, fallback_flags, fallback_status,
              query_status, paths, modes);
    write_line(line);
    ExitProcess(apply_status == ERROR_SUCCESS ? 0u : (UINT)apply_status);
}
