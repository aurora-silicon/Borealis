/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Logging and DDI-entry macros.
 *
 *   TR_LOG(fmt, ...)  - OutputDebugStringA debug print.
 *   TR_STUB(name)     - logs "Triton: STUB <name>" once per thunk.
 */

#ifndef TRITON_LOG_H_INCLUDED
#define TRITON_LOG_H_INCLUDED

#include <windows.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void triton_log_raw(const char *line)
{
    OutputDebugStringA(line);

    /*
     * Also append to a file when AURORA_TRITON_LOG names one.
     *
     * OutputDebugString alone is unreadable in this bring-up: dwm.exe and
     * LogonUI.exe run in session 1 while the only way in is an ssh shell in
     * session 0, and the DBWIN_BUFFER shared section is per-session -- a
     * listener on the far side captures nothing. That cost a diagnostic cycle.
     *
     * Opened and closed per line on purpose: this runs inside the compositor,
     * the process can be killed at any moment, and a held handle would both
     * lose buffered lines and keep the file locked against the host tooling.
     * Failure is silent by design; a diagnostic must never change behaviour.
     */
    {
        char path[MAX_PATH];
        DWORD n = GetEnvironmentVariableA("AURORA_TRITON_LOG", path,
                                          (DWORD)sizeof(path));
        if (n != 0u && n < (DWORD)sizeof(path)) {
            HANDLE h = CreateFileA(path, FILE_APPEND_DATA,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE |
                                       FILE_SHARE_DELETE,
                                   NULL, OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                DWORD len = (DWORD)strlen(line);
                (void)WriteFile(h, line, len, &written, NULL);
                CloseHandle(h);
            }
        }
    }
}

#define TR_LOG(fmt, ...) do {                                         \
        char _trbuf[512];                                             \
        _snprintf_s(_trbuf, sizeof(_trbuf), _TRUNCATE,                \
                    "Triton: " fmt "\n", ##__VA_ARGS__);              \
        triton_log_raw(_trbuf);                                       \
    } while (0)

#define TR_STUB(name) do {                                            \
        static LONG _seen = 0;                                        \
        if (InterlockedExchange(&_seen, 1) == 0)                      \
            TR_LOG("STUB %s", (name));                                \
    } while (0)

#ifdef __cplusplus
}
#endif

#endif /* TRITON_LOG_H_INCLUDED */
