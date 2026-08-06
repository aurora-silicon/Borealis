/* SPDX-License-Identifier: MIT */
/*
 * Registry access for the start mode and the caps-probe result.
 *
 * The result is written back into the device's driver key as a REG_BINARY so a
 * boot can be read over SSH with `reg query` and no debugger attached. That is
 * the whole point: the question this probe answers is worth one boot, and it
 * should not require a kernel debugger to collect.
 *
 * Everything here runs at PASSIVE_LEVEL from StartDevice/StopDevice only.
 */

#include "AppleAgxWddm.h"

#include <ntstrsafe.h>

/*
 * Read the start mode from the device's driver key -- the same key the INF's
 * AddReg SoftwareSettings section populates.
 *
 * Any failure resolves to DISABLED. That is not merely defensive: a driver that
 * cannot read its own configuration must not guess at a mode that publishes an
 * adapter.
 */
enum agxw_start_mode AgxwReadStartMode(_In_ DEVICE_OBJECT *PhysicalDeviceObject)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING valueName;
    ULONG resultLength = 0;
    enum agxw_start_mode mode = AGXW_START_MODE_DISABLED;
    /* KEY_VALUE_PARTIAL_INFORMATION plus a DWORD. */
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];

    if (PhysicalDeviceObject == NULL) {
        return AGXW_START_MODE_DISABLED;
    }

    status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER, KEY_READ, &key);
    if (!NT_SUCCESS(status)) {
        return AGXW_START_MODE_DISABLED;
    }

    RtlInitUnicodeString(&valueName, AGXW_START_MODE_VALUE_NAME);
    RtlZeroMemory(buffer, sizeof(buffer));
    status = ZwQueryValueKey(key, &valueName, KeyValuePartialInformation,
                             buffer, sizeof(buffer), &resultLength);
    if (NT_SUCCESS(status)) {
        const KEY_VALUE_PARTIAL_INFORMATION *info =
            (const KEY_VALUE_PARTIAL_INFORMATION *)buffer;

        /* Require the exact type and length. A REG_SZ "1" is not a mode
         * selection, and reading one as a DWORD would be reading whatever
         * followed it. */
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            ULONG raw = 0;

            RtlCopyMemory(&raw, info->Data, sizeof(raw));
            mode = agxw_start_mode_from_registry(raw, 1);
        }
    }

    ZwClose(key);
    return mode;
}

/*
 * Persist the probe record. Best-effort: failing to write telemetry must never
 * change what the driver does, so the status is deliberately discarded and the
 * function returns void.
 */
VOID AgxwWriteProbeResult(_In_ DEVICE_OBJECT *PhysicalDeviceObject,
                          _In_ const struct agxw_probe_result *Result)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING valueName;

    if (PhysicalDeviceObject == NULL || Result == NULL) {
        return;
    }

    status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER,
                                     KEY_READ | KEY_WRITE, &key);
    if (!NT_SUCCESS(status)) {
        return;
    }

    RtlInitUnicodeString(&valueName, AGXW_PROBE_VALUE_NAME);
    (VOID)ZwSetValueKey(key, &valueName, 0, REG_BINARY, (PVOID)Result,
                        (ULONG)sizeof(*Result));
    ZwClose(key);
}
