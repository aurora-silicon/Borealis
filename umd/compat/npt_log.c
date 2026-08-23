/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Diagnostic output for the Aurora UMD and the vendored Triton code.
 *
 * OutputDebugStringA rather than stderr: a UMD is loaded into the application's
 * process, which usually has no console, and writing to its stderr would
 * interleave with -- or be swallowed by -- whatever the application is doing
 * with its own streams.  The debugger channel is the one place a driver can
 * emit without perturbing its host.
 */

#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifndef AGX_GPU_DIAG
#define AGX_GPU_DIAG 0
#endif

void AuroraUmdLogImpl(const char *fmt, ...);

void
AuroraUmdLogImpl(const char *fmt, ...)
{
#if AGX_GPU_DIAG >= 2
    char buf[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (n < 0)
        return;
    /* vsnprintf always NUL-terminates within the buffer; truncation is
     * acceptable for a diagnostic and is preferable to a heap allocation on
     * a path that may run during teardown. */
    OutputDebugStringA(buf);
#else
    (void)fmt;
#endif
}

/* ---------------------------------------------------------------------------
 * abort() forensics.
 *
 * dwm.exe dies at ucrtbase!abort+0x3c -- resolved from the guest's own export
 * table, so it is a plain abort(), not a stack-cookie or invalid-parameter
 * fail-fast.  DXVK is already eliminated: all seven of its worker threads are
 * guarded and none fired, and dwm's DXVK log carries zero errors.  WER is no
 * help either -- full dumps are ~290 MB and never finalize during a crash
 * loop, leaving a zero-filled stream directory.
 *
 * So capture the stack ourselves.  UCRT's abort() raises SIGABRT BEFORE it
 * calls __fastfail, so a handler installed here runs first and can record who
 * called it.  Frames are reported as module+offset because the shipped
 * binaries are stripped; that is exactly the form needed to symbolize against
 * the local unstripped build.
 *
 * OutputDebugStringA (what AuroraUmdLogImpl uses) is useless without a
 * debugger attached, hence the explicit file.
 * ------------------------------------------------------------------------- */

#if AGX_GPU_DIAG >= 2
#include <signal.h>

#define AURORA_ABORT_LOG "C:\\aurora\\logs\\triton-abort.log"

static void
AuroraAbortAppend(const char *text)
{
    HANDLE h = CreateFileA(AURORA_ABORT_LOG, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD written = 0;

    if (h == INVALID_HANDLE_VALUE)
        return;
    (void)WriteFile(h, text, (DWORD)strlen(text), &written, NULL);
    CloseHandle(h);
}

static void
AuroraReportStack(const char *reason)
{
    PVOID frames[48];
    char line[512];
    USHORT captured;
    USHORT i;

    captured = RtlCaptureStackBackTrace(0, 48, frames, NULL);

    _snprintf_s(line, sizeof line, _TRUNCATE,
                "\n=== AURORA %s pid=%lu tid=%lu frames=%u ===\n",
                reason, (unsigned long)GetCurrentProcessId(),
                (unsigned long)GetCurrentThreadId(), (unsigned)captured);
    AuroraAbortAppend(line);

    for (i = 0; i < captured; i++) {
        HMODULE mod = NULL;
        char path[MAX_PATH];
        const char *name = "?";
        unsigned long long off = 0ull;

        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)frames[i], &mod) &&
            GetModuleFileNameA(mod, path, (DWORD)sizeof path) != 0) {
            const char *slash = strrchr(path, '\\');

            name = slash != NULL ? slash + 1 : path;
            off = (unsigned long long)((char *)frames[i] - (char *)mod);
        }
        _snprintf_s(line, sizeof line, _TRUNCATE,
                    "  [%02u] %p  %s+0x%llx\n",
                    (unsigned)i, frames[i], name, off);
        AuroraAbortAppend(line);
    }
}

static void
AuroraAbortHandler(int signal_number)
{
    (void)signal_number;
    AuroraReportStack("SIGABRT");
    /* Do not return: abort() semantics still apply.  _exit avoids re-entering
     * the CRT's abort path and looping through this handler. */
    _exit(3);
}

static LONG WINAPI
AuroraUnhandledFilter(EXCEPTION_POINTERS *info)
{
    char line[256];

    _snprintf_s(line, sizeof line, _TRUNCATE,
                "\n=== AURORA UNHANDLED code=0x%08lx addr=%p ===\n",
                info != NULL ? info->ExceptionRecord->ExceptionCode : 0ul,
                info != NULL ? info->ExceptionRecord->ExceptionAddress : NULL);
    AuroraAbortAppend(line);
    AuroraReportStack("UNHANDLED");
    return EXCEPTION_CONTINUE_SEARCH;
}

__attribute__((constructor)) static void
AuroraInstallAbortForensics(void)
{
    signal(SIGABRT, AuroraAbortHandler);
    (void)SetUnhandledExceptionFilter(AuroraUnhandledFilter);
}
#endif
