/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 Windows probe for the real \\.\AGXKMD render node.
 *
 * This intentionally stops short of SUBMIT.  GET_PARAMS, GET_TIME, VM_CREATE,
 * and QUEUE_CREATE exercise the live measured identity, architectural clock,
 * UAT context, firmware queue-memory, and DeviceControl publication paths
 * without inventing a fake AGX command stream.  Closing the handle is also a
 * fail-safe cleanup path because the KMD owns every object per file handle.
 */

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <stdint.h>

#include "kmd_uapi.h"

static HANDLE g_stdout;
static HANDLE g_device = INVALID_HANDLE_VALUE;

static void
zero_bytes(void *pointer, uint32_t size)
{
    volatile uint8_t *bytes = (volatile uint8_t *)pointer;

    while (size-- != 0)
        *bytes++ = 0;
}

static void
write_bytes(const char *text, DWORD length)
{
    DWORD written;

    if (g_stdout != NULL && g_stdout != INVALID_HANDLE_VALUE)
        (void)WriteFile(g_stdout, text, length, &written, NULL);
}

static void
write_text(const char *text)
{
    DWORD length = 0;

    while (text[length] != '\0')
        length++;
    write_bytes(text, length);
}

static void
write_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char output[18];
    uint32_t i;

    output[0] = '0';
    output[1] = 'x';
    for (i = 0; i < 16; i++)
        output[2 + i] = digits[(value >> ((15u - i) * 4u)) & 0xfu];
    write_bytes(output, sizeof(output));
}

static void
write_u32(uint32_t value)
{
    char output[10];
    uint32_t length = 0;

    do {
        output[length++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0);
    while (length != 0) {
        length--;
        write_bytes(&output[length], 1);
    }
}

static void
write_key_u32(const char *key, uint32_t value)
{
    write_text(key);
    write_u32(value);
    write_text("\r\n");
}

static void
write_key_hex64(const char *key, uint64_t value)
{
    write_text(key);
    write_hex64(value);
    write_text("\r\n");
}

__declspec(noreturn) static void
fail_last_error(const char *operation)
{
    DWORD error = GetLastError();

    write_text("FAIL operation=");
    write_text(operation);
    write_text(" win32_error=");
    write_hex64(error);
    write_text("\r\n");
    if (g_device != INVALID_HANDLE_VALUE)
        CloseHandle(g_device);
    ExitProcess(1);
}

static void
ioctl_in(uint32_t id, void *buffer, uint32_t size, const char *operation)
{
    DWORD returned;

    if (!DeviceIoControl(g_device, NTASI_KMD_UAPI_CTL(id), buffer, size,
                         NULL, 0, &returned, NULL))
        fail_last_error(operation);
}

static void
ioctl_inout(uint32_t id, void *buffer, uint32_t size,
            const char *operation)
{
    DWORD returned;

    if (!DeviceIoControl(g_device, NTASI_KMD_UAPI_CTL(id), buffer, size,
                         buffer, size, &returned, NULL))
        fail_last_error(operation);
    if (returned != size) {
        SetLastError(ERROR_BAD_LENGTH);
        fail_last_error(operation);
    }
}

void
mainCRTStartup(void)
{
    struct ntasi_kmd_uapi_params_global params;
    struct ntasi_kmd_uapi_get_params get_params;
    struct ntasi_kmd_uapi_get_time get_time;
    struct ntasi_kmd_uapi_vm_create vm_create;
    struct ntasi_kmd_uapi_queue_create queue_create;
    struct ntasi_kmd_uapi_queue_destroy queue_destroy;
    struct ntasi_kmd_uapi_vm_destroy vm_destroy;

    g_stdout = GetStdHandle(STD_OUTPUT_HANDLE);
    g_device = CreateFileW(L"\\\\.\\AGXKMD", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_device == INVALID_HANDLE_VALUE)
        fail_last_error("CreateFileW");

    zero_bytes(&params, sizeof(params));
    zero_bytes(&get_params, sizeof(get_params));
    get_params.pointer = (uint64_t)(uintptr_t)&params;
    get_params.size = sizeof(params);
    ioctl_in(NTASI_KMD_UAPI_GET_PARAMS, &get_params, sizeof(get_params),
             "GET_PARAMS");

    write_key_u32("gpu_generation=", params.gpu_generation);
    write_key_u32("gpu_variant=", params.gpu_variant);
    write_key_hex64("gpu_revision=", params.gpu_revision);
    write_key_hex64("chip_id=", params.chip_id);
    write_key_u32("dies=", params.num_dies);
    write_key_u32("clusters=", params.num_clusters_total);
    write_key_u32("cores_per_cluster=", params.num_cores_per_cluster);
    write_key_u32("max_frequency_khz=", params.max_frequency_khz);
    write_key_hex64("core_mask_0=", params.core_masks[0]);
    write_key_hex64("core_mask_1=", params.core_masks[1]);
    write_key_hex64("vm_start=", params.vm_start);
    write_key_hex64("vm_end=", params.vm_end);
    write_key_hex64("vm_kernel_min_size=", params.vm_kernel_min_size);

    zero_bytes(&get_time, sizeof(get_time));
    ioctl_inout(NTASI_KMD_UAPI_GET_TIME, &get_time, sizeof(get_time),
                "GET_TIME");
    write_key_hex64("gpu_timestamp_ns=", get_time.gpu_timestamp);

    if (params.vm_end <= params.vm_start ||
        params.vm_kernel_min_size == 0 ||
        params.vm_kernel_min_size > params.vm_end - params.vm_start) {
        SetLastError(ERROR_INVALID_DATA);
        fail_last_error("GET_PARAMS_VM_RANGE");
    }

    zero_bytes(&vm_create, sizeof(vm_create));
    vm_create.kernel_start = params.vm_end - params.vm_kernel_min_size;
    vm_create.kernel_end = params.vm_end;
    ioctl_inout(NTASI_KMD_UAPI_VM_CREATE, &vm_create, sizeof(vm_create),
                "VM_CREATE");
    write_key_u32("vm_id=", vm_create.vm_id);

    zero_bytes(&queue_create, sizeof(queue_create));
    queue_create.vm_id = vm_create.vm_id;
    queue_create.priority = NTASI_KMD_UAPI_PRIORITY_MEDIUM;
    ioctl_inout(NTASI_KMD_UAPI_QUEUE_CREATE, &queue_create,
                sizeof(queue_create), "QUEUE_CREATE");
    write_key_u32("queue_id=", queue_create.queue_id);

    zero_bytes(&queue_destroy, sizeof(queue_destroy));
    queue_destroy.queue_id = queue_create.queue_id;
    ioctl_in(NTASI_KMD_UAPI_QUEUE_DESTROY, &queue_destroy,
             sizeof(queue_destroy), "QUEUE_DESTROY");

    zero_bytes(&vm_destroy, sizeof(vm_destroy));
    vm_destroy.vm_id = vm_create.vm_id;
    ioctl_in(NTASI_KMD_UAPI_VM_DESTROY, &vm_destroy, sizeof(vm_destroy),
             "VM_DESTROY");

    CloseHandle(g_device);
    g_device = INVALID_HANDLE_VALUE;
    write_text("PASS hardware_identity_time_vm_queue_lifecycle\r\n");
    ExitProcess(0);
}
