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
 * Persist the probe record when its caller's reason passes the runtime policy.
 * Best-effort: failing to write telemetry must never change driver behavior.
 */
VOID AgxwWriteProbeResult(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_probe_result *Result,
    _In_ enum agxw_diagnostics_persistence_reason Reason)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING valueName;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        Result == NULL ||
        !AgxwDiagnosticsPersistenceEnabled(Adapter, Reason)) {
        return;
    }

    status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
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
 * best-effort overwrite is diagnostic-only. Normal records require FULL;
 * startup boundaries and real failures remain available without a debugger.
 */
VOID AgxwWriteAdmissionTrace(
    _In_opt_ PAGXW_ADAPTER Adapter,
    _In_ UINT32 Stage,
    _In_ UINT32 Detail,
    _In_ NTSTATUS Status,
    _In_ UINT32 Arg0,
    _In_ UINT32 Arg1,
    _In_ UINT32 Arg2,
    _In_ enum agxw_diagnostics_persistence_reason Reason)
{
    struct agxw_admission_trace trace;
    HANDLE key = NULL;
    NTSTATUS open_status;
    UNICODE_STRING value_name;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        !AgxwDiagnosticsPersistenceEnabled(Adapter, Reason) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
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
        Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE, &key);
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
VOID AgxwWriteDisplayAllocationTrace(
    PAGXW_ADAPTER Adapter,
    enum agxw_diagnostics_persistence_reason Reason)
{
    struct agxw_display_allocation_trace snapshot;
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING value_name;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        !AgxwDiagnosticsPersistenceEnabled(Adapter, Reason) ||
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
VOID AgxwWriteSetAddressTrace(
    PAGXW_ADAPTER Adapter,
    enum agxw_diagnostics_persistence_reason Reason)
{
    struct agxw_set_address_trace snapshot;
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING value_name;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        !AgxwDiagnosticsPersistenceEnabled(Adapter, Reason) ||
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
/*
 * Has the GPU already been started in this boot?
 *
 * A PnP disable/enable unloads and reloads the image, so no static survives to
 * answer it, and "are the PMGR domains ACTIVE?" is not an answer either --
 * m1n1 hands the GPU off powered, so a cold boot looks identical to a restart.
 * A VOLATILE registry key does answer it exactly: it outlives the driver
 * image, and the kernel drops it at reboot.
 *
 * Returns TRUE when a previous instance already ran in this boot.  Fails
 * closed (FALSE, i.e. "cold") so a registry problem can never turn a cold boot
 * into a spurious power cycle.
 */
/*
 * Read one DWORD from the devnode's driver key.  Returns FALSE (leaving
 * *Value untouched) when the value is absent or is not a DWORD, so a caller
 * can keep its own default without having to distinguish the two.
 */
BOOLEAN AgxwReadDriverKeyDword(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ PCWSTR Name,
    _Out_ ULONG *Value)
{
    HANDLE key = NULL;
    UNICODE_STRING valueName;
    NTSTATUS status;
    ULONG resultLength = 0;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];

    if (PhysicalDeviceObject == NULL || Name == NULL || Value == NULL) {
        return FALSE;
    }
    status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER, KEY_READ, &key);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    RtlInitUnicodeString(&valueName, Name);
    RtlZeroMemory(buffer, sizeof(buffer));
    status = ZwQueryValueKey(key, &valueName, KeyValuePartialInformation,
                             buffer, sizeof(buffer), &resultLength);
    ZwClose(key);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    {
        const KEY_VALUE_PARTIAL_INFORMATION *info =
            (const KEY_VALUE_PARTIAL_INFORMATION *)buffer;

        if (info->Type != REG_DWORD || info->DataLength != sizeof(ULONG)) {
            return FALSE;
        }
        RtlCopyMemory(Value, info->Data, sizeof(*Value));
    }
    return TRUE;
}

BOOLEAN AgxwClaimUptimeMarkerNamed(_In_ PCWSTR KeyPath)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    ULONG disposition = 0;
    NTSTATUS status;

    RtlInitUnicodeString(&path, KeyPath);
    InitializeObjectAttributes(&attributes, &path,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    status = ZwCreateKey(&key, KEY_WRITE, &attributes, 0, NULL,
                         REG_OPTION_VOLATILE, &disposition);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    ZwClose(key);
    return disposition == REG_OPENED_EXISTING_KEY;
}

BOOLEAN AgxwClaimUptimeStartMarker(VOID)
{
    return AgxwClaimUptimeMarkerNamed(
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\AppleAgxWddmUptime");
}

/*
 * Has StartDevice already run once in this boot?
 *
 * Separate key from the power-domain marker above on purpose: that one decides
 * whether the PMGR reconcile runs, and creating it earlier would make a cold
 * boot look like a restart.
 */
/*
 * Snapshot every devnode knob that a raised-IRQL path consults.
 *
 * Called from AgxwStartDevice, which is PASSIVE_LEVEL; the readers are not.
 * A knob absent from the key leaves its cached value at zero, which is the
 * documented default for all three.
 */
_Use_decl_annotations_
VOID AgxwLoadTunables(PAGXW_ADAPTER Adapter)
{
    ULONG value;

    if (Adapter == NULL || KeGetCurrentIrql() > PASSIVE_LEVEL) {
        return;
    }
    value = 0;
    (VOID)AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                 L"AgxwSuppressVsync", &value);
    (VOID)InterlockedExchange(&Adapter->TunableSuppressVsync, (LONG)value);
    value = 0;
    (VOID)AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                 L"AgxwDisableCopyElision", &value);
    (VOID)InterlockedExchange(&Adapter->TunableDisableCopyElision,
                              (LONG)value);
    value = 0;
    (VOID)AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                 L"AgxwFrameBufferTestPattern", &value);
    (VOID)InterlockedExchange(&Adapter->TunableFrameBufferTestPattern,
                              (LONG)value);
    /* SAFE-BY-DEFAULT: absent knob = 0 = the base-revision MPO Check refuses
     * every plane, so dxgkrnl can consult the flip gate but can never switch
     * a source to MPO flips.  See the field comment in AppleAgxWddm.h for
     * why accepting one is unsafe until MPO-typed vsync reporting exists. */
    /* ON by default, and this is the app-open blank fix.
     *
     * A primary created for a new swapchain is zero-filled, because every
     * backing pool lease is zeroed. DWM is damage driven and will not compose
     * into it until the next damage event, which on a static desktop is
     * seconds away, so publishing it puts a black frame on the panel. That is
     * the blank, and it ends the moment the user touches anything.
     *
     * Seeding copies the frame currently on the panel into the new primary
     * before it is published, so the transition shows the previous image
     * instead of black and DWM composes over it when it gets round to it.
     *
     * This replaces four attempts at HOLDING the flip instead, every one of
     * which failed on the same structural point -- holding breaks the dequeue
     * loop and the worker re-arms immediately, so the hold bound was also the
     * only spin bound. 0.1.715 (2 s deadline, held=90121) and 0.1.717 (no
     * bound, held=1138296) spun until completion starved and paging poisoned.
     * 0.1.740 parked with no bound and dxgkrnl's own present timeout TDR'd the
     * adapter (held=346 forced=0, FIRMWARE_DOWN count=5). 0.1.747 paced the
     * park from the vsync tick and HUNG the machine twice, because queueing a
     * flip worker at 60 Hz in front of locks held for ~40 ms starves the
     * critical work queue.
     *
     * Seeding needs none of that. There is no hold, no timer, no pacing and no
     * spin: it is one bounded copy on the publish pass. It costs a full-surface
     * copy per NEW swapchain, not per frame, and if it fails the failure is
     * counted and publication proceeds exactly as it does today. */
    value = 1;
    (VOID)AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                 L"AgxwDisplaySeedPolicy", &value);
    (VOID)InterlockedExchange(&Adapter->TunableDisplaySeedPolicy,
                              (LONG)value);
    value = 0;
    (VOID)AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                 L"AgxwDirectFlushPolicy", &value);
    (VOID)InterlockedExchange(&Adapter->TunableDirectFlushPolicy,
                              (LONG)value);
    value = 0;
    (VOID)AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                 L"AgxwMpoAllowFlip", &value);
    (VOID)InterlockedExchange(&Adapter->TunableMpoAllowFlip, (LONG)value);
    /* v91 alias-map failure locus: -1 = "never", because page 0 is a legal
     * failing index and adapter memory zero-initializes. */
    (VOID)InterlockedExchange(&Adapter->CddAliasMapFailPage, -1);
    (VOID)InterlockedExchange(&Adapter->CddAliasMapFailSite, 0);
    /* Full capture is forensic and opt-in. Missing, malformed, or out-of-range
     * values resolve to OFF so a clean install cannot accidentally run page
     * walks, physical reads, registry writes, or trace capture on hot paths. */
    value = AGXW_DIAG_LEVEL_OFF;
    if (!AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                AGXW_DIAGNOSTICS_LEVEL_VALUE_NAME, &value) ||
        value > AGXW_DIAG_LEVEL_FULL) {
        value = AGXW_DIAG_LEVEL_OFF;
    }
    (VOID)InterlockedExchange(&Adapter->TunableDiagnosticsLevel,
                              (LONG)value);
    (VOID)InterlockedExchange(&Adapter->TunablesLoaded, 1);
}

BOOLEAN AgxwClaimStartDeviceMarker(VOID)
{
    return AgxwClaimUptimeMarkerNamed(
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\AppleAgxWddmStarted");
}

VOID AgxwWriteLatestFullStartResult(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_full_start_result *Result,
    _In_opt_ const struct apple_pmgr_gpu_trace *PmgrTrace)
{
    HANDLE key = NULL;
    NTSTATUS status;
    UNICODE_STRING validName;
    UNICODE_STRING resultName;
    UNICODE_STRING attemptsName;
    ULONG marker = 0;
    ULONG attempts = 0;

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
                         AGXW_FULL_START_LATEST_VALID_VALUE_NAME);
    RtlInitUnicodeString(&resultName, AGXW_FULL_START_LATEST_VALUE_NAME);
    RtlInitUnicodeString(&attemptsName, AGXW_FULL_START_ATTEMPTS_VALUE_NAME);

    /* Same invalidate-write-commit order the first-result writer uses: a torn
     * record read after a bugcheck must be detectable, not merely unlikely. */
    marker = 0;
    status = ZwSetValueKey(key, &validName, 0, REG_DWORD, &marker,
                           (ULONG)sizeof(marker));
    if (!NT_SUCCESS(status)) {
        goto Done;
    }
    (VOID)ZwFlushKey(key);
    status = ZwSetValueKey(key, &resultName, 0, REG_BINARY, (PVOID)Result,
                           (ULONG)sizeof(*Result));
    if (!NT_SUCCESS(status)) {
        goto Done;
    }
    (VOID)ZwFlushKey(key);
    marker = AGXW_FULL_START_COMMIT_VALUE;
    (VOID)ZwSetValueKey(key, &validName, 0, REG_DWORD, &marker,
                        (ULONG)sizeof(marker));

    /* The PMGR step that produced the result, written as plain DWORDs beside
     * the record.  The full-start struct has no room for it, and without it a
     * POWER_DOMAINS failure says only "hardware error" -- which of GPX read,
     * AFR PS_MIN program, AFR activate or GFX activate refused is the entire
     * question when the domain is already powered from a previous instance. */
    {
        UNICODE_STRING stepName;
        UNICODE_STRING rcName;
        UNICODE_STRING observedName;
        ULONG value;

        RtlInitUnicodeString(&stepName, L"AgxwFullStartPmgrStep");
        RtlInitUnicodeString(&rcName, L"AgxwFullStartPmgrRc");
        RtlInitUnicodeString(&observedName, L"AgxwFullStartPmgrObserved");
        value = PmgrTrace != NULL ? PmgrTrace->step : 0u;
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value,
                            (ULONG)sizeof(value));
        value = PmgrTrace != NULL ? (ULONG)PmgrTrace->rc : 0u;
        (VOID)ZwSetValueKey(key, &rcName, 0, REG_DWORD, &value,
                            (ULONG)sizeof(value));
        value = PmgrTrace != NULL ? PmgrTrace->observed : 0u;
        (VOID)ZwSetValueKey(key, &observedName, 0, REG_DWORD, &value,
                            (ULONG)sizeof(value));

        /* The registers the failing step judged.  "step 14 ROLLBACK, rc -6"
         * names the unwind, not the transition that needed unwinding; only
         * the GPX/AFR/GFX snapshots say which domain refused and why. */
        RtlInitUnicodeString(&stepName, L"AgxwFullStartPmgrGpx");
        value = PmgrTrace != NULL ? PmgrTrace->gpx : 0u;
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFullStartPmgrAfr");
        value = PmgrTrace != NULL ? PmgrTrace->afr : 0u;
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFullStartPmgrAfrMin");
        value = PmgrTrace != NULL ? PmgrTrace->afr_after_min : 0u;
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFullStartPmgrGfx");
        value = PmgrTrace != NULL ? PmgrTrace->gfx : 0u;
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFullStartPmgrPollUs");
        value = PmgrTrace != NULL ? PmgrTrace->poll_us : 0u;
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));

        RtlInitUnicodeString(&stepName, L"AgxwFullStartGateMask");
        value = (ULONG)InterlockedCompareExchange(
            &AgxwPowerGateRefuseMask, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value,
                            (ULONG)sizeof(value));

        /* What the restart reconcile did: whether a live coprocessor was
         * inherited and halted, and whether the inherited-ACTIVE domains were
         * adopted and power-cycled.  A restart that fails in POWER_DOMAINS is
         * otherwise indistinguishable from a cold-boot hardware fault. */
        /* Which resource check refused the grant, and what it was handed.
         * A bare STATUS_DEVICE_CONFIGURATION_ERROR out of the contract stage
         * names none of a dozen sites, and the devnode is stopped by the time
         * anyone can ask. */
        {
            static const struct {
                PCWSTR Name;
                volatile LONG *Value;
            } ResourceForensics[] = {
                { L"AgxwResAcqFailureSite", &AgxwResourceAcquireFailureSite },
                { L"AgxwResAcqInterruptCount",
                  &AgxwResourceAcquireInterruptCount },
                { L"AgxwResAcqDisplayInterrupts",
                  &AgxwResourceAcquireDisplayInterruptCount },
                { L"AgxwResAcqFirstDisplayVector",
                  &AgxwResourceAcquireFirstDisplayVector },
                { L"AgxwResAcqFinalizeResult",
                  &AgxwResourceAcquireFinalizeResult },
                { L"AgxwResAcqMemoryCount", &AgxwResourceAcquireMemoryCount },
                { L"AgxwResAcqDisplayResult",
                  &AgxwResourceAcquireDisplayResult },
                { L"AgxwResAcqDisplayDegraded",
                  &AgxwResourceAcquireDisplayDegraded },
            };
            ULONG index;

            for (index = 0; index < RTL_NUMBER_OF(ResourceForensics);
                 index++) {
                RtlInitUnicodeString(&stepName, ResourceForensics[index].Name);
                value = (ULONG)InterlockedCompareExchange(
                    ResourceForensics[index].Value, 0, 0);
                (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value,
                                    (ULONG)sizeof(value));
            }
        }

        RtlInitUnicodeString(&stepName, L"AgxwRestartAscInherited");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartAscInherited, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartAscStopStatus");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartAscStopStatus, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartAdopted");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartAdoptedCount, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartAdoptDown");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartAdoptDownStatus, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartEscalated");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartEscalatedCount, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartDriveAfr");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartDriveAfrStatus, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartDriveAfrObserved");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartDriveAfrObserved, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartDriveGfx");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartDriveGfxStatus, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartDriveGfxObserved");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartDriveGfxObserved, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartRootCleared");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartKernelRootCleared, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFwStartFlags");
        value = (ULONG)InterlockedCompareExchange(&AgxwFirmwareStartFlags, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFwStartResult");
        value = (ULONG)InterlockedCompareExchange(&AgxwFirmwareStartResult, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFwPlatformStatus");
        value = (ULONG)InterlockedCompareExchange(&AgxwFirmwarePlatformStatus, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwLastUatResult");
        value = (ULONG)InterlockedCompareExchange(&AgxwLastUatResult, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwAcquireCount");
        value = (ULONG)InterlockedCompareExchange(&AgxwPowerAcquireCount, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFirstAcquireAfr");
        value = (ULONG)InterlockedCompareExchange(&AgxwFirstAcquireAfr, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwFirstAcquireGfx");
        value = (ULONG)InterlockedCompareExchange(&AgxwFirstAcquireGfx, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartGfxDown");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartGfxDownStatus, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartGfxDownObserved");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartGfxDownObserved, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartGfxCycle");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartGfxCycleStatus, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartGfxCycleObserved");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartGfxCycleObserved, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
        RtlInitUnicodeString(&stepName, L"AgxwRestartRecovCleared");
        value = (ULONG)InterlockedCompareExchange(&AgxwRestartRecoveryCleared, 0, 0);
        (VOID)ZwSetValueKey(key, &stepName, 0, REG_DWORD, &value, (ULONG)sizeof(value));
    }

    /* How many FULL starts this adapter has attempted. 1 means the record
     * describes a cold boot; anything higher means it describes a restart,
     * which is the case that previously left no evidence. */
    if (!AgxwReadRegistryDword(
            key, AGXW_FULL_START_ATTEMPTS_VALUE_NAME, &attempts)) {
        attempts = 0;
    }
    attempts++;
    (VOID)ZwSetValueKey(key, &attemptsName, 0, REG_DWORD, &attempts,
                        (ULONG)sizeof(attempts));
    (VOID)ZwFlushKey(key);

Done:
    ZwClose(key);
}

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
    AGXW_VA_DIAG_DWORD(L"AgxwPagingFailureCount", PagingFailureCount);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingFailureStatus", PagingFailureStatus);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingFailureOperation", PagingFailureOperation);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingFailureDetail", PagingFailureDetail);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateFlags", PagingUpdateFlags);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateLevel", PagingUpdateLevel);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateStartIndex", PagingUpdateStartIndex);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateEntryCount", PagingUpdateEntryCount);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateHasAllocation",
                      PagingUpdateAllocationPresent);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateMode", PagingUpdateMode);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateFirstVaLow", PagingUpdateFirstVaLow);
    AGXW_VA_DIAG_DWORD(L"AgxwPagingUpdateFirstVaHigh", PagingUpdateFirstVaHigh);
#undef AGXW_VA_DIAG_DWORD
    /* Failure-only paging evidence must survive an immediate dxgmms2
     * bugcheck. ZwSetValueKey alone can remain only in the lazy hive cache. */
    if (InterlockedCompareExchange(
            &Adapter->PagingFailureCount, 0, 0) != 0) {
        (VOID)ZwFlushKey(key);
    }
    ZwClose(key);
}

_Use_decl_annotations_
VOID AgxwVaDiagFlushIfDirty(
    PAGXW_ADAPTER Adapter,
    enum agxw_diagnostics_persistence_reason Reason)
{
    /* A normal flush is forensic capture, not scalar counting. Failure
     * callers opt in explicitly; cumulative failure counters never decide
     * whether a later successful DDI may touch the registry. */
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        !AgxwDiagnosticsPersistenceEnabled(Adapter, Reason) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedExchange(&Adapter->VaDiagDirty, 0) == 0) {
        return;
    }
    AgxwWriteVaInterlockDiagnostics(
        Adapter->PhysicalDeviceObject, Adapter);
}
