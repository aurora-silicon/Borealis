/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Read-only QueryDisplayConfig probe for ARM64 bring-up targets. */
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

static HANDLE output_file = INVALID_HANDLE_VALUE;

static void out(const char *text)
{
    DWORD written;
    HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);

    if (handle != INVALID_HANDLE_VALUE && handle != NULL) {
        (void)WriteFile(handle, text, lstrlenA(text), &written, NULL);
    }
    if (output_file != INVALID_HANDLE_VALUE) {
        (void)WriteFile(output_file, text, lstrlenA(text), &written, NULL);
    }
}

static void print_luid(char *line, const LUID *luid)
{
    wsprintfA(line, "%08lx:%08lx", (ULONG)luid->HighPart,
              luid->LowPart);
}

static void probe(UINT32 query_flags)
{
    DISPLAYCONFIG_PATH_INFO *paths = NULL;
    DISPLAYCONFIG_MODE_INFO *modes = NULL;
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    LONG rc;
    char line[1024];
    UINT32 index;

    rc = GetDisplayConfigBufferSizes(query_flags, &path_count, &mode_count);
    wsprintfA(line, "BUFFER flags=0x%08lx rc=%ld paths=%lu modes=%lu\r\n",
              query_flags, rc, path_count, mode_count);
    out(line);
    if (rc != ERROR_SUCCESS || path_count == 0 || mode_count == 0) {
        return;
    }
    paths = (DISPLAYCONFIG_PATH_INFO *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY,
        (SIZE_T)path_count * sizeof(*paths));
    modes = (DISPLAYCONFIG_MODE_INFO *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY,
        (SIZE_T)mode_count * sizeof(*modes));
    if (paths == NULL || modes == NULL) {
        out("OOM\r\n");
        goto done;
    }
    rc = QueryDisplayConfig(query_flags, &path_count, paths, &mode_count,
                            modes, NULL);
    wsprintfA(line, "QUERY flags=0x%08lx rc=%ld paths=%lu modes=%lu\r\n",
              query_flags, rc, path_count, mode_count);
    out(line);
    if (rc != ERROR_SUCCESS) {
        goto done;
    }
    for (index = 0; index < path_count; index++) {
        DISPLAYCONFIG_PATH_INFO *path = &paths[index];
        DISPLAYCONFIG_TARGET_DEVICE_NAME target;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source;
        char source_luid[32];
        char target_luid[32];
        LONG source_rc;
        LONG target_rc;

        print_luid(source_luid, &path->sourceInfo.adapterId);
        print_luid(target_luid, &path->targetInfo.adapterId);
        wsprintfA(
            line,
            "PATH[%lu] flags=0x%08lx src=%s/%lu mode=%lu status=0x%08lx "
            "tgt=%s/%lu mode=%lu avail=%lu rotation=%u scaling=%u "
            "refresh=%lu/%lu scan=%u output=%u\r\n",
            index, path->flags, source_luid, path->sourceInfo.id,
            path->sourceInfo.modeInfoIdx, path->sourceInfo.statusFlags,
            target_luid, path->targetInfo.id,
            path->targetInfo.modeInfoIdx,
            path->targetInfo.targetAvailable ? 1ul : 0ul,
            (UINT)path->targetInfo.rotation, (UINT)path->targetInfo.scaling,
            path->targetInfo.refreshRate.Numerator,
            path->targetInfo.refreshRate.Denominator,
            (UINT)path->targetInfo.scanLineOrdering,
            (UINT)path->targetInfo.outputTechnology);
        out(line);

        ZeroMemory(&source, sizeof(source));
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path->sourceInfo.adapterId;
        source.header.id = path->sourceInfo.id;
        source_rc = DisplayConfigGetDeviceInfo(&source.header);
        wsprintfA(line, "  SOURCE rc=%ld gdi=%ls\r\n", source_rc,
                  source_rc == ERROR_SUCCESS ? source.viewGdiDeviceName : L"");
        out(line);

        ZeroMemory(&target, sizeof(target));
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path->targetInfo.adapterId;
        target.header.id = path->targetInfo.id;
        target_rc = DisplayConfigGetDeviceInfo(&target.header);
        wsprintfA(line,
                  "  TARGET rc=%ld flags=0x%08lx tech=%u connector=%lu "
                  "monitor=%ls path=%ls\r\n",
                  target_rc,
                  target_rc == ERROR_SUCCESS ? target.flags.value : 0,
                  target_rc == ERROR_SUCCESS
                      ? (UINT)target.outputTechnology
                      : 0,
                  target_rc == ERROR_SUCCESS ? target.connectorInstance : 0,
                  target_rc == ERROR_SUCCESS
                      ? target.monitorFriendlyDeviceName
                      : L"",
                  target_rc == ERROR_SUCCESS ? target.monitorDevicePath : L"");
        out(line);
    }
    for (index = 0; index < mode_count; index++) {
        DISPLAYCONFIG_MODE_INFO *mode = &modes[index];
        char luid[32];

        print_luid(luid, &mode->adapterId);
        if (mode->infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            wsprintfA(line,
                      "MODE[%lu] SOURCE adapter=%s id=%lu %lux%lu "
                      "format=%u position=%ld,%ld\r\n",
                      index, luid, mode->id,
                      mode->sourceMode.width, mode->sourceMode.height,
                      (UINT)mode->sourceMode.pixelFormat,
                      mode->sourceMode.position.x,
                      mode->sourceMode.position.y);
        } else if (mode->infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            const DISPLAYCONFIG_VIDEO_SIGNAL_INFO *signal =
                &mode->targetMode.targetVideoSignalInfo;
            wsprintfA(line,
                      "MODE[%lu] TARGET adapter=%s id=%lu active=%lux%lu "
                      "total=%lux%lu v=%I64u/%I64u h=%I64u/%I64u "
                      "pixel=%I64u standard=%u scan=%u\r\n",
                      index, luid, mode->id,
                      signal->activeSize.cx, signal->activeSize.cy,
                      signal->totalSize.cx, signal->totalSize.cy,
                      signal->vSyncFreq.Numerator,
                      signal->vSyncFreq.Denominator,
                      signal->hSyncFreq.Numerator,
                      signal->hSyncFreq.Denominator, signal->pixelRate,
                      (UINT)signal->videoStandard,
                      (UINT)signal->scanLineOrdering);
        } else {
            wsprintfA(line, "MODE[%lu] type=%u adapter=%s id=%lu\r\n",
                      index, (UINT)mode->infoType, luid, mode->id);
        }
        out(line);
    }

done:
    if (modes != NULL) {
        (void)HeapFree(GetProcessHeap(), 0, modes);
    }
    if (paths != NULL) {
        (void)HeapFree(GetProcessHeap(), 0, paths);
    }
}

void mainCRTStartup(void)
{
    output_file = CreateFileW(
        L"C:\\NTASI\\agxw-display-config-probe.txt", GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    probe(QDC_ONLY_ACTIVE_PATHS);
    probe(QDC_ALL_PATHS);
    if (output_file != INVALID_HANDLE_VALUE) {
        CloseHandle(output_file);
    }
    ExitProcess(0);
}
