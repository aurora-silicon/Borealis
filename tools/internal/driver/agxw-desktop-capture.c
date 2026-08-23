/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Read-only composed-desktop capture used during Apple AGX/DCP bring-up.
 * The executable is launched on WinSta0\\Winlogon by the fixed secure-console
 * helper and writes only the two fixed diagnostic files below.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdint.h>
#include <stdio.h>

#define AGXW_CAPTURE_BMP L"C:\\NTASI\\agxw-desktop-capture.bmp"
#define AGXW_CAPTURE_TXT L"C:\\NTASI\\agxw-desktop-capture.txt"

static int write_all(HANDLE file, const void *data, DWORD size)
{
    const unsigned char *cursor = (const unsigned char *)data;

    while (size != 0u) {
        DWORD written = 0u;

        if (!WriteFile(file, cursor, size, &written, NULL) || written == 0u)
            return 0;
        cursor += written;
        size -= written;
    }
    return 1;
}

int main(void)
{
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    BITMAPINFO info;
    BITMAPFILEHEADER header;
    HDC screen = NULL;
    HDC memory = NULL;
    HBITMAP bitmap = NULL;
    HGDIOBJ old_bitmap = NULL;
    HANDLE output = INVALID_HANDLE_VALUE;
    void *pixels = NULL;
    uint64_t nonblack = 0u;
    uint64_t hash = UINT64_C(1469598103934665603);
    uint64_t pixel_count;
    DWORD image_bytes;
    DWORD error = ERROR_SUCCESS;
    FILE *metadata = NULL;
    int captured = 0;
    int result = 1;

    SetProcessDPIAware();
    if (width <= 0 || height <= 0 ||
        (uint64_t)(unsigned int)width * (uint64_t)(unsigned int)height >
            UINT32_MAX / 4u) {
        error = ERROR_INVALID_DATA;
        goto done;
    }
    pixel_count = (uint64_t)(unsigned int)width * (uint64_t)(unsigned int)height;
    image_bytes = (DWORD)(pixel_count * 4u);

    ZeroMemory(&info, sizeof(info));
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1u;
    info.bmiHeader.biBitCount = 32u;
    info.bmiHeader.biCompression = BI_RGB;
    info.bmiHeader.biSizeImage = image_bytes;

    screen = GetDC(NULL);
    if (screen == NULL) {
        error = GetLastError();
        goto done;
    }
    memory = CreateCompatibleDC(screen);
    if (memory == NULL) {
        error = GetLastError();
        goto done;
    }
    bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, NULL, 0u);
    if (bitmap == NULL || pixels == NULL) {
        error = GetLastError();
        goto done;
    }
    old_bitmap = SelectObject(memory, bitmap);
    if (old_bitmap == NULL || old_bitmap == HGDI_ERROR) {
        error = GetLastError();
        old_bitmap = NULL;
        goto done;
    }
    if (!BitBlt(memory, 0, 0, width, height, screen, left, top,
                SRCCOPY | CAPTUREBLT)) {
        error = GetLastError();
        goto done;
    }
    GdiFlush();
    captured = 1;

    for (uint64_t index = 0u; index < pixel_count; index++) {
        const uint32_t value = ((const uint32_t *)pixels)[index] & UINT32_C(0x00ffffff);

        if (value != 0u)
            nonblack++;
        hash ^= value;
        hash *= UINT64_C(1099511628211);
    }

    ZeroMemory(&header, sizeof(header));
    header.bfType = UINT16_C(0x4d42);
    header.bfOffBits = sizeof(header) + sizeof(info.bmiHeader);
    header.bfSize = header.bfOffBits + image_bytes;
    output = CreateFileW(AGXW_CAPTURE_BMP, GENERIC_WRITE, 0u, NULL,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (output == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        goto done;
    }
    if (!write_all(output, &header, sizeof(header)) ||
        !write_all(output, &info.bmiHeader, sizeof(info.bmiHeader)) ||
        !write_all(output, pixels, image_bytes)) {
        error = GetLastError();
        goto done;
    }
    result = 0;

done:
    if (output != INVALID_HANDLE_VALUE)
        CloseHandle(output);
    if (old_bitmap != NULL)
        SelectObject(memory, old_bitmap);
    if (bitmap != NULL)
        DeleteObject(bitmap);
    if (memory != NULL)
        DeleteDC(memory);
    if (screen != NULL)
        ReleaseDC(NULL, screen);

    metadata = _wfopen(AGXW_CAPTURE_TXT, L"wb");
    if (metadata != NULL) {
        fprintf(metadata,
                "capture_api=Win32.GDI.BitBlt\\r\\n"
                "desktop=WinSta0\\\\Winlogon\\r\\n"
                "captured=%d\\r\\n"
                "result=%d\\r\\n"
                "win32_error=%lu\\r\\n"
                "left=%d\\r\\n"
                "top=%d\\r\\n"
                "width=%d\\r\\n"
                "height=%d\\r\\n"
                "pixels=%llu\\r\\n"
                "nonblack=%llu\\r\\n"
                "nonblack_fraction=%.9f\\r\\n"
                "pixel_hash_fnv64=%016llx\\r\\n",
                captured, result, (unsigned long)error, left, top, width,
                height, (unsigned long long)((width > 0 && height > 0)
                                                 ? (uint64_t)(unsigned int)width *
                                                       (uint64_t)(unsigned int)height
                                                 : 0u),
                (unsigned long long)nonblack,
                pixel_count != 0u ? (double)nonblack / (double)pixel_count : 0.0,
                (unsigned long long)hash);
        fclose(metadata);
    }
    return result;
}
