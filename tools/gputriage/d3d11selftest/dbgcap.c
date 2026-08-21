/*
 * Capture OutputDebugStringA traffic to a file.
 *
 * The Aurora UMD logs through the debugger channel (umd/compat/npt_log.c:
 * "a UMD is loaded into the application's process, which usually has no
 * console"), so its present-path decisions are invisible without a listener.
 * DWM is the process we need to watch and we cannot attach a debugger to it,
 * so implement the DBWIN protocol directly: own the shared buffer, and every
 * OutputDebugStringA in the system lands here.
 *
 * The objects are created with a permissive DACL because the writers live in
 * other sessions and other integrity levels.
 *
 *   dbgcap.exe <out-file> <seconds>
 */
#include <windows.h>
#include <sddl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "C:\\ProgramData\\AuroraSilicon\\dbgwin.log";
    int secs = argc > 2 ? atoi(argv[2]) : 30;
    const char *prefix = argc > 3 && strcmp(argv[3], "local") == 0
                             ? ""
                             : "Global\\";
    char ready_name[64];
    char data_name[64];
    char buffer_name[64];

    snprintf(ready_name, sizeof(ready_name), "%sDBWIN_BUFFER_READY", prefix);
    snprintf(data_name, sizeof(data_name), "%sDBWIN_DATA_READY", prefix);
    snprintf(buffer_name, sizeof(buffer_name), "%sDBWIN_BUFFER", prefix);

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:(A;;GA;;;WD)(A;;GA;;;AN)", SDDL_REVISION_1,
            &sa.lpSecurityDescriptor, NULL)) {
        printf("SDDL failed %lu\n", GetLastError());
        return 1;
    }

    HANDLE ready = CreateEventA(&sa, FALSE, FALSE, ready_name);
    HANDLE data  = CreateEventA(&sa, FALSE, FALSE, data_name);
    HANDLE map   = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE,
                                      0, 4096, buffer_name);
    if (!ready || !data || !map) {
        printf("create failed ready=%p data=%p map=%p err=%lu\n",
               ready, data, map, GetLastError());
        return 2;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS)
        printf("note: a listener already existed; sharing the buffer\n");

    unsigned char *buf = (unsigned char *)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 4096);
    if (!buf) { printf("MapViewOfFile failed %lu\n", GetLastError()); return 3; }

    FILE *f = fopen(out, "a");
    if (!f) { printf("cannot open %s\n", out); return 4; }
    printf("capturing to %s for %ds\n", out, secs);

    DWORD deadline = GetTickCount() + (DWORD)secs * 1000u;
    unsigned long lines = 0;
    while ((long)(GetTickCount() - deadline) < 0) {
        SetEvent(ready);
        if (WaitForSingleObject(data, 500) != WAIT_OBJECT_0)
            continue;
        DWORD pid = *(DWORD *)buf;
        const char *msg = (const char *)(buf + sizeof(DWORD));
        fprintf(f, "pid=%lu %.*s\n", (unsigned long)pid,
                (int)(4096 - sizeof(DWORD)), msg);
        lines++;
        if ((lines % 64) == 0) fflush(f);
    }
    fflush(f);
    fclose(f);
    printf("captured %lu lines\n", lines);
    return 0;
}
