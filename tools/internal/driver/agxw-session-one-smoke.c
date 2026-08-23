/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Fixed-purpose session-launch smoke test.  This deliberately imports only
 * KERNEL32 so a successful marker distinguishes basic process initialization
 * from USER32/GDI session attachment.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define AGXW_SESSION_SMOKE_PATH L"C:\\NTASI\\agxw-session-one-smoke.txt"

void mainCRTStartup(void)
{
    static const char marker[] = "AGXW_SESSION_ONE_SMOKE_PASS\r\n";
    HANDLE file;
    DWORD written = 0;

    file = CreateFileW(AGXW_SESSION_SMOKE_PATH, GENERIC_WRITE,
                       FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        ExitProcess(GetLastError());
    if (!WriteFile(file, marker, (DWORD)(sizeof(marker) - 1u),
                   &written, NULL) || written != sizeof(marker) - 1u) {
        DWORD error = GetLastError();
        CloseHandle(file);
        ExitProcess(error != ERROR_SUCCESS ? error : ERROR_WRITE_FAULT);
    }
    CloseHandle(file);
    ExitProcess(ERROR_SUCCESS);
}
