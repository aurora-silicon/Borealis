/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- crash-once-then-refuse start guard, and the AgxMaxInitStage
 * bring-up stage gate.
 *
 * WHY THIS FILE EXISTS
 * --------------------
 * Until 0.7.0.0 this driver read NO registry knob at all. That had two
 * consequences, and on 2026-08-01 both of them were paid for in boots:
 *
 *  1. There was no way to ask "does stage N kill the machine?" without
 *     building, staging and booting a different .sys. Every bisection step
 *     cost a boot.
 *
 *  2. There was no way for a start that killed the machine to STOP the next
 *     boot from repeating it. A driver whose start sequence takes the boot
 *     USB controller down is, with StartType=3 and a devnode that Windows
 *     starts on every boot, a boot loop -- and recovering a boot loop on this
 *     machine means physically moving the SSD to another host.
 *
 * Both knobs live under the driver's own software key (PLUGPLAY_REGKEY_DRIVER
 * -- the same key the start telemetry record is written to, so one `reg
 * query` shows the knobs, the guard and the outcome together), or under its
 * `Parameters` subkey, which wins when it exists.
 *
 * EVERY FAILURE HERE IS NON-FATAL, ON PURPOSE. A registry that cannot be read
 * yields an absent gate and an unarmed guard: a safety mechanism that cannot
 * run must never be able to refuse the device permanently, because clearing
 * THAT would need an offline hive edit, which costs two boots
 * (the source-level contract "Offline hive edits cost a boot").
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

/*
 * Open the driver software key, and prefer its `Parameters` subkey for the
 * two DWORD knobs.
 *
 * `Parameters` is where an INF's AddReg would conventionally put them, and
 * where an operator's muscle memory looks first; the software key root is
 * accepted as well so a single `reg add` on the key Device Manager already
 * shows ("Driver key" in Details) is enough. The guard record itself is
 * always written to the ROOT, next to AppleAgxGpuStartTelemetryV1.
 */
static NTSTATUS
AgxkmdStartGuardOpenRoot(PAGXKMD_DEVICE_CONTEXT Dev, ACCESS_MASK Access,
                         WDFKEY *Key)
{
    if (Dev == NULL || Dev->WdfDevice == NULL || Key == NULL)
        return STATUS_INVALID_PARAMETER;
    return WdfDeviceOpenRegistryKey(Dev->WdfDevice, PLUGPLAY_REGKEY_DRIVER,
                                    Access, WDF_NO_OBJECT_ATTRIBUTES, Key);
}

static NTSTATUS
AgxkmdStartGuardQueryUlong(WDFKEY Root, PCUNICODE_STRING Name, ULONG *Value)
{
    DECLARE_CONST_UNICODE_STRING(parametersName, L"Parameters");
    WDFKEY parameters = NULL;
    NTSTATUS status;

    status = WdfRegistryOpenKey(Root, &parametersName, KEY_READ,
                                WDF_NO_OBJECT_ATTRIBUTES, &parameters);
    if (NT_SUCCESS(status)) {
        status = WdfRegistryQueryULong(parameters, Name, Value);
        WdfRegistryClose(parameters);
        if (NT_SUCCESS(status))
            return status;
    }
    return WdfRegistryQueryULong(Root, Name, Value);
}

/*
 * Load the persisted record.
 *
 * A blob that this build cannot understand -- absent, wrong length, wrong
 * signature, future version -- is adopted as a SEEDED record, never as an
 * armed one. See ntasi_agx_start_guard_adopt().
 */
static VOID
AgxkmdStartGuardLoad(PAGXKMD_DEVICE_CONTEXT Dev, WDFKEY Root)
{
    DECLARE_CONST_UNICODE_STRING(guardName, APPLE_AGX_GPU_START_GUARD_VALUE);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFMEMORY memory = NULL;
    ULONG valueType = 0;
    size_t length = 0;
    PVOID buffer;
    NTSTATUS status;

    ntasi_agx_start_guard_seed(&Dev->StartGuard);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Dev->WdfDevice;
    status = WdfRegistryQueryMemory(Root, &guardName, NonPagedPoolNx,
                                    &attributes, &memory, &valueType);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
                   "AppleAgxGpu: no persisted start guard (0x%08lx); treating "
                   "this as a first, unarmed start\n", (ULONG)status);
        return;
    }
    buffer = WdfMemoryGetBuffer(memory, &length);
    if (valueType != REG_BINARY ||
        !ntasi_agx_start_guard_adopt(&Dev->StartGuard, buffer, length)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: persisted start guard is not readable by "
                   "this build (type=%lu length=%llu); treating it as unarmed "
                   "rather than refusing the device forever\n",
                   valueType, (unsigned long long)length);
    }
    WdfObjectDelete(memory);
}

/*
 * Persist the record and FLUSH IT.
 *
 * The flush is the entire point: the failure this guard protects against is a
 * bugcheck, and the registry lazy-writer does not run after a bugcheck. An
 * unflushed marker is exactly as useful as no marker at all.
 */
static VOID
AgxkmdStartGuardPersist(PAGXKMD_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(guardName, APPLE_AGX_GPU_START_GUARD_VALUE);
    WDFKEY key = NULL;
    NTSTATUS status;

    if (Dev == NULL)
        return;
    /*
     * REFUSE AT RAISED IRQL RATHER THAN BUGCHECK.
     *
     * Everything below -- WdfDeviceOpenRegistryKey, WdfRegistryAssignValue,
     * ZwFlushKey -- is PASSIVE_LEVEL-only and reaches PAGED pool through the
     * configuration manager. At DISPATCH_LEVEL that is an
     * IRQL_NOT_LESS_OR_EQUAL in the heap's LFH commit path, which takes the
     * whole machine down and destroys the evidence.
     *
     * NT_ASSERT would be the conventional guard and is useless here: it
     * compiles out of the release build that actually ships to this hardware,
     * which has no kernel debugger attached. A runtime test that declines and
     * SAYS SO converts a machine-killer into one skipped registry write and a
     * line in the log. The cost of being wrong is then a guard that stays
     * armed -- recoverable with AgxForceStart -- instead of a bugcheck.
     *
     * All three callers are believed passive (both entry points come from PnP
     * callbacks or from StartSettleTimer, which now states
     * WdfExecutionLevelPassive explicitly -- device.c). This is the belt to
     * that brace, and the only mechanism that would have named the driver had
     * the 2026-08-01 0xA been ours.
     */
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        Dev->StartTelemetry.start_guard_status = (int32_t)STATUS_INVALID_LEVEL;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: START GUARD NOT PERSISTED: called at IRQL %u, "
                   "not PASSIVE_LEVEL. Refusing the registry write instead of "
                   "bugchecking. THIS IS A DRIVER DEFECT -- a timer or "
                   "callback lost its passive execution level.\n",
                   (ULONG)KeGetCurrentIrql());
        return;
    }
    status = AgxkmdStartGuardOpenRoot(Dev, KEY_SET_VALUE, &key);
    if (!NT_SUCCESS(status)) {
        Dev->StartTelemetry.start_guard_status = (int32_t)status;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: START GUARD NOT PERSISTED: cannot open the "
                   "driver software key (0x%08lx). A start that kills the "
                   "machine will NOT be refused next boot.\n",
                   (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &guardName, REG_BINARY,
                                    (ULONG)sizeof(Dev->StartGuard),
                                    &Dev->StartGuard);
    Dev->StartTelemetry.start_guard_status = (int32_t)status;
    if (!NT_SUCCESS(status))
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: START GUARD NOT PERSISTED: "
                   "WdfRegistryAssignValue failed (0x%08lx)\n",
                   (ULONG)status);
    else {
        HANDLE rawHandle = WdfRegistryWdmGetHandle(key);

        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }
    WdfRegistryClose(key);
}

/* One-shot: an override that survived would defeat the guard entirely. */
static VOID
AgxkmdStartGuardConsumeForceStart(PAGXKMD_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(forceName,
                                 APPLE_AGX_GPU_FORCE_START_VALUE);
    DECLARE_CONST_UNICODE_STRING(parametersName, L"Parameters");
    WDFKEY key = NULL;
    WDFKEY parameters = NULL;

    if (!NT_SUCCESS(AgxkmdStartGuardOpenRoot(
            Dev, KEY_SET_VALUE | KEY_READ, &key)))
        return;
    (VOID)WdfRegistryRemoveValue(key, &forceName);
    if (NT_SUCCESS(WdfRegistryOpenKey(key, &parametersName,
                                      KEY_SET_VALUE | KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES,
                                      &parameters))) {
        (VOID)WdfRegistryRemoveValue(parameters, &forceName);
        WdfRegistryClose(parameters);
    }
    WdfRegistryClose(key);
}

enum ntasi_agx_start_guard_verdict
AgxkmdStartGuardEvaluate(PAGXKMD_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(stageName,
                                 APPLE_AGX_GPU_MAX_INIT_STAGE_VALUE);
    DECLARE_CONST_UNICODE_STRING(stepName,
                                 APPLE_AGX_GPU_MAX_FIRMWARE_STEP_VALUE);
    DECLARE_CONST_UNICODE_STRING(forceName,
                                 APPLE_AGX_GPU_FORCE_START_VALUE);
    WDFKEY key = NULL;
    ULONG maxStage = 0;
    ULONG maxStep = 0;
    ULONG force = 0;
    BOOLEAN gatePresent = FALSE;
    BOOLEAN stepGatePresent = FALSE;
    BOOLEAN forceStart = FALSE;
    enum ntasi_agx_start_guard_verdict verdict;
    NTSTATUS status;

    if (Dev == NULL)
        return NTASI_AGX_START_GUARD_ALLOW;

    ntasi_agx_start_guard_seed(&Dev->StartGuard);
    ntasi_agx_start_stage_gate_init(&Dev->StageGate, FALSE, 0);
    ntasi_agx_start_stage_gate_init(&Dev->FirmwareStepGate, FALSE, 0);
    Dev->StartGuardArmed = FALSE;

    status = AgxkmdStartGuardOpenRoot(Dev, KEY_READ, &key);
    if (NT_SUCCESS(status)) {
        if (NT_SUCCESS(AgxkmdStartGuardQueryUlong(key, &stageName,
                                                  &maxStage)))
            gatePresent = TRUE;
        if (NT_SUCCESS(AgxkmdStartGuardQueryUlong(key, &stepName, &maxStep)))
            stepGatePresent = TRUE;
        if (NT_SUCCESS(AgxkmdStartGuardQueryUlong(key, &forceName, &force)))
            forceStart = force != 0;
        AgxkmdStartGuardLoad(Dev, key);
        WdfRegistryClose(key);
    } else {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: cannot open the driver software key "
                   "(0x%08lx); the stage gate and the start guard are both "
                   "INACTIVE for this start\n", (ULONG)status);
    }

    ntasi_agx_start_stage_gate_init(&Dev->StageGate, gatePresent != FALSE,
                                    (uint32_t)maxStage);
    Dev->StartTelemetry.stage_gate_present = gatePresent ? 1u : 0u;
    Dev->StartTelemetry.stage_gate_max_stage = Dev->StageGate.max_stage;
    Dev->StartTelemetry.gate_stopped_stage = 0;

    ntasi_agx_start_stage_gate_init(&Dev->FirmwareStepGate,
                                    stepGatePresent != FALSE,
                                    (uint32_t)maxStep);
    Dev->StartTelemetry.firmware_step_gate_present = stepGatePresent ? 1u : 0u;
    Dev->StartTelemetry.firmware_step_gate_max =
        Dev->FirmwareStepGate.max_stage;
    Dev->StartTelemetry.firmware_gate_stopped_step = 0;
    Dev->StartTelemetry.firmware_step = (uint32_t)APPLE_AGX_GPU_FW_STEP_NONE;

    verdict = ntasi_agx_start_guard_evaluate(&Dev->StartGuard, forceStart);
    if (forceStart) {
        /* Apply the override to the persisted record, then take the value
         * away so it cannot silently disable the guard on every later boot. */
        AgxkmdClearFirstFailureTelemetry(Dev);
        ntasi_agx_start_guard_force_clear(&Dev->StartGuard);
        AgxkmdStartGuardPersist(Dev);
        AgxkmdStartGuardConsumeForceStart(Dev);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: AgxForceStart honoured; the crash-once "
                   "refusal is cleared for exactly this one start\n");
    }

    Dev->StartTelemetry.start_guard_flags = Dev->StartGuard.flags;
    Dev->StartTelemetry.start_guard_attempts = Dev->StartGuard.attempt_count;
    Dev->StartTelemetry.start_guard_unclean = Dev->StartGuard.unclean_count;
    Dev->StartTelemetry.start_guard_refusals = Dev->StartGuard.refuse_count;
    return verdict;
}

VOID
AgxkmdStartGuardArm(PAGXKMD_DEVICE_CONTEXT Dev,
                    enum apple_agx_gpu_stage Stage)
{
    if (Dev == NULL || Dev->StartGuardArmed)
        return;
    ntasi_agx_start_guard_arm(&Dev->StartGuard, (uint32_t)Stage,
                              (int32_t)STATUS_PENDING);
    Dev->StartGuardArmed = TRUE;
    Dev->StartTelemetry.start_guard_flags = Dev->StartGuard.flags;
    Dev->StartTelemetry.start_guard_attempts = Dev->StartGuard.attempt_count;
    Dev->StartTelemetry.start_guard_unclean = Dev->StartGuard.unclean_count;
    AgxkmdStartGuardPersist(Dev);
}

VOID
AgxkmdStartGuardNoteRefusal(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev == NULL)
        return;
    ntasi_agx_start_guard_note_refusal(&Dev->StartGuard);
    Dev->StartTelemetry.start_guard_flags = Dev->StartGuard.flags;
    Dev->StartTelemetry.start_guard_refusals = Dev->StartGuard.refuse_count;
    AgxkmdStartGuardPersist(Dev);
}

VOID
AgxkmdStartGuardDisarm(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev == NULL || !Dev->StartGuardArmed)
        return;
    ntasi_agx_start_guard_disarm(&Dev->StartGuard);
    Dev->StartGuardArmed = FALSE;
    Dev->StartTelemetry.start_guard_flags = Dev->StartGuard.flags;
    Dev->StartTelemetry.start_guard_unclean = Dev->StartGuard.unclean_count;
    AgxkmdStartGuardPersist(Dev);
}

BOOLEAN
AgxkmdStageAllowed(PAGXKMD_DEVICE_CONTEXT Dev, enum apple_agx_gpu_stage Stage)
{
    if (Dev == NULL)
        return TRUE;
    if (ntasi_agx_start_stage_gate_allows(&Dev->StageGate, (uint32_t)Stage))
        return TRUE;
    /* Record the FIRST stage the gate refused; later stages are refused as a
     * consequence and would only overwrite the interesting one. */
    if (Dev->StartTelemetry.gate_stopped_stage == 0)
        Dev->StartTelemetry.gate_stopped_stage = (uint32_t)Stage;
    Dev->StartTelemetry.flags |= APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: AgxMaxInitStage=%lu stops the start before "
               "stage %lu. This is the registry gate, NOT a hardware "
               "failure.\n",
               (ULONG)Dev->StageGate.max_stage, (ULONG)Stage);
    return FALSE;
}

/*
 * Firmware-boot sub-step instrumentation.
 *
 * `stage` cannot name anything inside AgxkmdFirmwareBoot(): the stage numbers
 * are frozen and monotonic and there is no room between 12 and 13. These two
 * functions do for stage 12 what power.c's power_up_step does for stage 10 --
 * they name the sub-step in the published record, and let a registry DWORD cap
 * how far the sequence may go.
 */
VOID
AgxkmdFirmwareStepReached(PAGXKMD_DEVICE_CONTEXT Dev,
                          enum apple_agx_gpu_firmware_step Step)
{
    if (Dev == NULL)
        return;
    /* The record's contract is "the furthest point reached", so never move
     * backwards -- a D0 cycle that gets less far must not erase evidence of
     * how far this boot once got. */
    if ((uint32_t)Step > Dev->StartTelemetry.firmware_step)
        Dev->StartTelemetry.firmware_step = (uint32_t)Step;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
               "AppleAgxGpu: firmware boot completed step %lu\n",
               (ULONG)Step);
}

BOOLEAN
AgxkmdFirmwareStepAllowed(PAGXKMD_DEVICE_CONTEXT Dev,
                          enum apple_agx_gpu_firmware_step Step)
{
    if (Dev == NULL)
        return TRUE;
    if (ntasi_agx_start_stage_gate_allows(&Dev->FirmwareStepGate,
                                          (uint32_t)Step))
        return TRUE;
    /* Record the FIRST refused step; later ones are refused as a consequence
     * and would only overwrite the interesting one. */
    if (Dev->StartTelemetry.firmware_gate_stopped_step == 0)
        Dev->StartTelemetry.firmware_gate_stopped_step = (uint32_t)Step;
    Dev->StartTelemetry.flags |=
        APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_STEP_GATED;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: AgxMaxFirmwareStep=%lu stops firmware boot "
               "before step %lu. This is the registry gate, NOT a hardware "
               "failure.\n",
               (ULONG)Dev->FirmwareStepGate.max_stage, (ULONG)Step);
    return FALSE;
}

/*
 * The start survived.
 *
 * KMDF connects this device's interrupt AFTER EvtDeviceD0Entry returns, and
 * the 0.6.0.0 failure took the machine down after that point, so no callback
 * inside the start sequence can honestly claim the start worked. Surviving a
 * wall-clock interval with the interrupt live is the weakest claim that is
 * still true, and it is enough: a bugcheck before this fires leaves the
 * marker armed on disk and the next start refuses.
 */
VOID
AgxkmdEvtStartSettleTimer(_In_ WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAGXKMD_DEVICE_CONTEXT devCtx;

    if (device == NULL)
        return;
    devCtx = AgxkmdGetDeviceContext(device);
    if (devCtx == NULL)
        return;
    if (devCtx->FirmwareBooted) {
        NTSTATUS initStatus =
            AgxkmdFirmwareObserveDeviceControlInitialize(devCtx);

        if (initStatus != STATUS_SUCCESS && initStatus != STATUS_PENDING) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: DeviceControl Initialize observation "
                       "failed after start settle: 0x%08lx\n",
                       (ULONG)initStatus);
        }
    }
    AgxkmdStartGuardDisarm(devCtx);
    devCtx->StartTelemetry.flags |=
        APPLE_AGX_GPU_TELEMETRY_FLAG_START_SETTLED;
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_START_SETTLED,
                         STATUS_SUCCESS);
}
