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

/* ResetFromTimeout persists the exact pre-reset command/UAT evidence here.
 * D3DKMT adapter calls can remain blocked while dxgkrnl dismantles the failed
 * scheduler epoch, but the device driver key stays readable over SSH.  One
 * REG_BINARY update is atomic; the record's own magic/version/size rejects a
 * stale or incompatible payload. */
VOID AgxwWritePagingDiagnostics(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_paging_diagnostics *Diagnostics)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING value_name;

    if (PhysicalDeviceObject == NULL || Diagnostics == NULL ||
        Diagnostics->magic != AGXW_PAGING_DIAGNOSTICS_MAGIC ||
        Diagnostics->version != AGXW_PAGING_DIAGNOSTICS_VERSION ||
        Diagnostics->struct_size != sizeof(*Diagnostics) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    status = IoOpenDeviceRegistryKey(
        PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status)) {
        return;
    }
    RtlInitUnicodeString(
        &value_name, AGXW_PAGING_DIAGNOSTICS_VALUE_NAME);
    status = ZwSetValueKey(
        key, &value_name, 0, REG_BINARY, (PVOID)Diagnostics,
        (ULONG)sizeof(*Diagnostics));
    if (NT_SUCCESS(status)) {
        status = ZwFlushKey(key);
    }
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxWddm: paging diagnostics write failed: "
                   "0x%08lx\n", (ULONG)status);
    }
    ZwClose(key);
}

/*
 * Record the last process/device/context admission boundary reached during
 * dxgkrnl adapter finalization. These callbacks run at PASSIVE_LEVEL, and the
 * tiny best-effort overwrite is diagnostic-only: it lets a Code 43 distinguish
 * a KMD refusal from a later dxgkrnl allocation failure without a debugger.
 */
VOID AgxwWriteAdmissionTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ UINT32 Stage,
    _In_ UINT32 Detail,
    _In_ NTSTATUS Status,
    _In_ UINT32 Arg0,
    _In_ UINT32 Arg1,
    _In_ UINT32 Arg2)
{
    struct agxw_admission_trace trace;
    HANDLE key = NULL;
    NTSTATUS open_status;
    UNICODE_STRING value_name;

    if (PhysicalDeviceObject == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    RtlZeroMemory(&trace, sizeof(trace));
    trace.Magic = AGXW_ADMISSION_TRACE_MAGIC;
    trace.Version = AGXW_ADMISSION_TRACE_VERSION;
    trace.StructSize = (UINT32)sizeof(trace);
    trace.Stage = Stage;
    trace.Detail = Detail;
    trace.Status = (INT32)Status;
    trace.Arg0 = Arg0;
    trace.Arg1 = Arg1;
    trace.Arg2 = Arg2;

    open_status = IoOpenDeviceRegistryKey(
        PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(open_status)) {
        return;
    }
    RtlInitUnicodeString(&value_name, AGXW_ADMISSION_TRACE_VALUE_NAME);
    (VOID)ZwSetValueKey(key, &value_name, 0, REG_BINARY,
                        &trace, (ULONG)sizeof(trace));
    ZwClose(key);
}

_Use_decl_annotations_
VOID AgxwInitializeDisplayAllocationTrace(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    RtlZeroMemory(&Adapter->DisplayAllocationTrace,
                  sizeof(Adapter->DisplayAllocationTrace));
    Adapter->DisplayAllocationTrace.Magic =
        AGXW_DISPLAY_ALLOCATION_TRACE_MAGIC;
    Adapter->DisplayAllocationTrace.Version =
        AGXW_DISPLAY_ALLOCATION_TRACE_VERSION;
    Adapter->DisplayAllocationTrace.StructSize =
        (UINT32)sizeof(Adapter->DisplayAllocationTrace);
    RtlZeroMemory(&Adapter->SetAddressTrace,
                  sizeof(Adapter->SetAddressTrace));
    Adapter->SetAddressTrace.Magic = AGXW_SET_ADDRESS_TRACE_MAGIC;
    Adapter->SetAddressTrace.Version = AGXW_SET_ADDRESS_TRACE_VERSION;
    Adapter->SetAddressTrace.StructSize =
        (UINT32)sizeof(Adapter->SetAddressTrace);
}

_Use_decl_annotations_
VOID AgxwWriteDisplayAllocationTrace(PAGXW_ADAPTER Adapter)
{
    struct agxw_display_allocation_trace snapshot;
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING value_name;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    RtlCopyMemory(&snapshot, &Adapter->DisplayAllocationTrace,
                  sizeof(snapshot));
    if (snapshot.Magic != AGXW_DISPLAY_ALLOCATION_TRACE_MAGIC ||
        snapshot.Version != AGXW_DISPLAY_ALLOCATION_TRACE_VERSION ||
        snapshot.StructSize != sizeof(snapshot))
        return;

    status = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status))
        return;
    RtlInitUnicodeString(&value_name,
                         AGXW_DISPLAY_ALLOCATION_TRACE_VALUE_NAME);
    (VOID)ZwSetValueKey(key, &value_name, 0, REG_BINARY,
                        &snapshot, (ULONG)sizeof(snapshot));
    ZwClose(key);
}

_Use_decl_annotations_
VOID AgxwWriteSetAddressTrace(PAGXW_ADAPTER Adapter)
{
    struct agxw_set_address_trace snapshot;
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING value_name;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    RtlCopyMemory(&snapshot, &Adapter->SetAddressTrace,
                  sizeof(snapshot));
    if (snapshot.Magic != AGXW_SET_ADDRESS_TRACE_MAGIC ||
        snapshot.Version != AGXW_SET_ADDRESS_TRACE_VERSION ||
        snapshot.StructSize != sizeof(snapshot))
        return;

    status = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status))
        return;
    RtlInitUnicodeString(&value_name, AGXW_SET_ADDRESS_TRACE_VALUE_NAME);
    (VOID)ZwSetValueKey(key, &value_name, 0, REG_BINARY,
                        &snapshot, (ULONG)sizeof(snapshot));
    ZwClose(key);
}

static BOOLEAN AgxwReadRegistryDword(_In_ HANDLE Key,
                                     _In_ PCWSTR ValueName,
                                     _Out_ PULONG Value)
{
    UNICODE_STRING valueName;
    ULONG resultLength = 0;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    const KEY_VALUE_PARTIAL_INFORMATION *info;
    NTSTATUS status;

    if (Key == NULL || ValueName == NULL || Value == NULL) {
        return FALSE;
    }
    RtlInitUnicodeString(&valueName, ValueName);
    RtlZeroMemory(buffer, sizeof(buffer));
    status = ZwQueryValueKey(Key, &valueName, KeyValuePartialInformation,
                             buffer, sizeof(buffer), &resultLength);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    info = (const KEY_VALUE_PARTIAL_INFORMATION *)buffer;
    if (info->Type != REG_DWORD || info->DataLength != sizeof(*Value)) {
        return FALSE;
    }
    RtlCopyMemory(Value, info->Data, sizeof(*Value));
    return TRUE;
}

/*
 * Preserve the first FULL attempt across PnP retries and resets. The valid
 * DWORD is a commit record, not merely a version: every preceding write is
 * flushed before it becomes AGXW_FULL_START_COMMIT_VALUE. A reset at any
 * earlier instruction therefore leaves an explicitly invalid record.
 *
 * Best-effort telemetry must not alter StartDevice's result. Once committed,
 * the record is intentionally immutable until an operator deletes both values
 * to start a new experiment.
 */
VOID AgxwWriteFirstFullStartResult(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_full_start_result *Result)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING validName;
    UNICODE_STRING resultName;
    ULONG marker = 0;

    if (PhysicalDeviceObject == NULL ||
        !agxw_full_start_result_valid(Result)) {
        return;
    }

    status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER,
                                     KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status)) {
        return;
    }

    RtlInitUnicodeString(&validName,
                         AGXW_FULL_START_FIRST_VALID_VALUE_NAME);
    RtlInitUnicodeString(&resultName, AGXW_FULL_START_FIRST_VALUE_NAME);

    if (AgxwReadRegistryDword(
            key, AGXW_FULL_START_FIRST_VALID_VALUE_NAME, &marker) &&
        marker == AGXW_FULL_START_COMMIT_VALUE) {
        ZwClose(key);
        return;
    }

    marker = 0;
    status = ZwSetValueKey(key, &validName, 0, REG_DWORD, &marker,
                           (ULONG)sizeof(marker));
    if (!NT_SUCCESS(status)) {
        goto Done;
    }
    status = ZwFlushKey(key);
    if (!NT_SUCCESS(status)) {
        goto Done;
    }

    status = ZwSetValueKey(key, &resultName, 0, REG_BINARY, (PVOID)Result,
                           (ULONG)sizeof(*Result));
    if (!NT_SUCCESS(status)) {
        goto Done;
    }
    status = ZwFlushKey(key);
    if (!NT_SUCCESS(status)) {
        goto Done;
    }

    marker = AGXW_FULL_START_COMMIT_VALUE;
    status = ZwSetValueKey(key, &validName, 0, REG_DWORD, &marker,
                           (ULONG)sizeof(marker));
    if (!NT_SUCCESS(status)) {
        goto Done;
    }
    status = ZwFlushKey(key);

Done:
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxWddm: FULL-start telemetry write failed: "
                   "0x%08lx\n", (ULONG)status);
    }
    ZwClose(key);
}

/* The RTKit trace is already frozen before rollback and carries an internal
 * valid-last word. Persist it only after the outer transaction has returned;
 * registry I/O inside a firmware callback would make recovery reentrant. */
VOID AgxwWriteFirmwareBootTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_firmware_boot_trace *Trace)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING valueName;

    if (PhysicalDeviceObject == NULL || Trace == NULL ||
        Trace->magic != AGXW_FIRMWARE_BOOT_TRACE_MAGIC ||
        Trace->version != AGXW_FIRMWARE_BOOT_TRACE_VERSION ||
        Trace->struct_size != sizeof(*Trace) || Trace->valid != 1u ||
        Trace->reserved != 0u) {
        return;
    }
    status = IoOpenDeviceRegistryKey(
        PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status)) {
        return;
    }
    RtlInitUnicodeString(&valueName,
                         AGXW_FIRMWARE_BOOT_TRACE_VALUE_NAME);
    status = ZwSetValueKey(key, &valueName, 0, REG_BINARY,
                           (PVOID)Trace, (ULONG)sizeof(*Trace));
    if (NT_SUCCESS(status)) {
        status = ZwFlushKey(key);
    }
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxWddm: firmware boot trace write failed: "
                   "0x%08lx\n", (ULONG)status);
    }
    ZwClose(key);
}

/* AAST follows the same split-phase rule as AWFT: MMIO is sampled while the
 * transaction still owns every aperture, but registry I/O happens only after
 * agxw_hardware_start has returned and completed any rollback. Keeping a
 * distinct magic/version/size preserves the deployed AWFT v1 decoder exactly. */
VOID AgxwWriteAscBootTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_asc_boot_trace *Trace)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING valueName;

    if (PhysicalDeviceObject == NULL || Trace == NULL ||
        Trace->magic != AGXW_ASC_BOOT_TRACE_MAGIC ||
        Trace->version != AGXW_ASC_BOOT_TRACE_VERSION ||
        Trace->struct_size != sizeof(*Trace) || Trace->valid != 1u ||
        Trace->sample_flags == 0u ||
        (Trace->sample_flags & ~AGXW_ASC_BOOT_TRACE_FLAG_MASK) != 0u ||
        (Trace->sample_flags & AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE) == 0u ||
        ((Trace->sample_flags & AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL) != 0u &&
         (Trace->sample_flags & AGXW_ASC_BOOT_TRACE_FLAG_POST_RELEASE) == 0u) ||
        Trace->reserved_header != 0u || Trace->reserved_tail != 0u) {
        return;
    }
    status = IoOpenDeviceRegistryKey(
        PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status)) {
        return;
    }
    RtlInitUnicodeString(&valueName, AGXW_ASC_BOOT_TRACE_VALUE_NAME);
    status = ZwSetValueKey(key, &valueName, 0, REG_BINARY,
                           (PVOID)Trace, (ULONG)sizeof(*Trace));
    if (NT_SUCCESS(status)) {
        status = ZwFlushKey(key);
    }
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxWddm: ASC boot trace write failed: "
                   "0x%08lx\n", (ULONG)status);
    }
    ZwClose(key);
}

/* One-boot VA-interlock triage census.
 *
 * The shared AgxwAdmissionTrace record is last-writer-wins and proved
 * ambiguous under concurrent create traffic.  These are individual REG_DWORD
 * values under the same device driver key; cumulative counters cannot be
 * overwritten into ambiguity and two reads (before/after reproducing the
 * hang) give exact deltas.  PASSIVE only; increments happen elsewhere at any
 * IRQL, this function is the sole registry toucher. */
static VOID AgxwVaDiagWriteDword(
    _In_ HANDLE Key, _In_ PCWSTR Name, _In_ ULONG Value)
{
    UNICODE_STRING value_name;

    RtlInitUnicodeString(&value_name, Name);
    (VOID)ZwSetValueKey(Key, &value_name, 0, REG_DWORD, &Value,
                        (ULONG)sizeof(Value));
}

_Use_decl_annotations_
VOID AgxwWriteVaInterlockDiagnostics(
    DEVICE_OBJECT *PhysicalDeviceObject, PAGXW_ADAPTER Adapter)
{
    HANDLE key = NULL;
    NTSTATUS status;

    if (PhysicalDeviceObject == NULL || Adapter == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    status = IoOpenDeviceRegistryKey(
        PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status)) {
        return;
    }
#define AGXW_VA_DIAG_DWORD(name, field)                                     \
    AgxwVaDiagWriteDword(                                                   \
        key, name,                                                          \
        (ULONG)InterlockedCompareExchange(&Adapter->field, 0, 0))
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcTotal", VaDiagCcTotal);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcSysAdmit", VaDiagCcSystemAdmit);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcSysRefuse", VaDiagCcSystemRefuse);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcNullAdmit", VaDiagCcNullAdmit);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcNullRefuse", VaDiagCcNullRefuse);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcUserAdmit", VaDiagCcUserAdmit);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcOtherRefuse", VaDiagCcOtherRefuse);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcLastKFlags", VaDiagCcLastKernelFlags);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcLastKNode", VaDiagCcLastKernelNode);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCcLastKPriv", VaDiagCcLastKernelPrivSize);
    AGXW_VA_DIAG_DWORD(L"AgxwVaUptCount", VaDiagUptCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaUptZeroPage", VaDiagUptZeroPageCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaUptZeroPageLevel", VaDiagUptZeroPageLevel);
    AGXW_VA_DIAG_DWORD(L"AgxwVaFlushTlb", VaDiagFlushTlbCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaTokens", VaDiagTokenCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaByteFree", VaDiagByteFreeCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaLastDmaPtr", VaDiagLastDmaPtrLow);
    AGXW_VA_DIAG_DWORD(L"AgxwVaLastDmaSize", VaDiagLastDmaSize);
    AGXW_VA_DIAG_DWORD(L"AgxwVaPkVirtCount", VaDiagPagingVirtCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaPkVirtLastFence", VaDiagPagingVirtLastFence);
    AGXW_VA_DIAG_DWORD(L"AgxwVaPkLegacyCount", LegacySubmitDiagEntryCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaPkLegacyLastFence", LegacySubmitDiagFence);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCompleted", VaDiagPagingCompletedCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaLastCompletedFence", LastCompletedFence);
    AGXW_VA_DIAG_DWORD(L"AgxwVaQcfCount", VaDiagQcfCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaOpMap", VaDiagOpMapCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaOpUnmap", VaDiagOpUnmapCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaOpOther", VaDiagOpOtherCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaOpOtherLastCode", VaDiagOpOtherLastCode);
    AGXW_VA_DIAG_DWORD(L"AgxwVaBfUptVaLow", VaDiagLastBfUptVaLow);
    AGXW_VA_DIAG_DWORD(L"AgxwVaBfUptVaHigh", VaDiagLastBfUptVaHigh);
    AGXW_VA_DIAG_DWORD(L"AgxwVaBfUptFlags", VaDiagLastBfUptFlags);
    AGXW_VA_DIAG_DWORD(L"AgxwVaBfUptInfo", VaDiagLastBfUptInfo);
    AGXW_VA_DIAG_DWORD(L"AgxwVaTokUptVaLow", VaDiagLastTokUptVaLow);
    AGXW_VA_DIAG_DWORD(L"AgxwVaTokUptVaHigh", VaDiagLastTokUptVaHigh);
    AGXW_VA_DIAG_DWORD(L"AgxwVaTokUptFlags", VaDiagLastTokUptFlags);
    AGXW_VA_DIAG_DWORD(L"AgxwVaTokUptInfo", VaDiagLastTokUptInfo);
    AGXW_VA_DIAG_DWORD(L"AgxwVaClsCompanion", VaDiagClsCompanionCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaClsGlobal", VaDiagClsGlobalCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaClsUnknown", VaDiagClsUnknownCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaLastCompanionCtx", VaDiagLastCompanionCtxLow);
    AGXW_VA_DIAG_DWORD(L"AgxwVaLastGlobalCtx", VaDiagLastGlobalCtxLow);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCompanionTok", VaDiagCompanionTokCount);
    AGXW_VA_DIAG_DWORD(L"AgxwVaCompanionBf", VaDiagCompanionBfCount);
    AGXW_VA_DIAG_DWORD(L"AgxwShadowFullSyncPages", AllocationShadowFullSyncPages);
    AGXW_VA_DIAG_DWORD(L"AgxwShadowSubmitTimeouts",
                      AllocationShadowSubmissionTimeouts);
    AGXW_VA_DIAG_DWORD(L"AgxwShadowSyncFailures", AllocationShadowSyncFailures);
    AGXW_VA_DIAG_DWORD(L"AgxwZcLeaf64KValid", ZcLeaf64KValidCount);
    AGXW_VA_DIAG_DWORD(L"AgxwZcLeaf4KValid", ZcLeaf4KValidCount);
#undef AGXW_VA_DIAG_DWORD
    ZwClose(key);
}

_Use_decl_annotations_
VOID AgxwVaDiagFlushIfDirty(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedExchange(&Adapter->VaDiagDirty, 0) == 0) {
        return;
    }
    AgxwWriteVaInterlockDiagnostics(
        Adapter->PhysicalDeviceObject, Adapter);
}
