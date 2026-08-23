/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- AgxMaxInitStage and AgxMaxFirmwareStep bring-up gates.
 *
 * These opt-in diagnostic gates live under the driver's software key (or its
 * Parameters subkey). An absent or unreadable gate always permits the normal
 * start. The former persistent crash/start-refusal mechanism was retired:
 * AppleAgxGpu now attempts a normal start on every boot and requires no
 * operator override.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

/*
 * Open the driver software key, and prefer its `Parameters` subkey for the
 * two optional DWORD gates.
 *
 * `Parameters` is where an INF's AddReg would conventionally put them, and
 * where an operator's muscle memory looks first; the software key root is
 * accepted as well so a single `reg add` on the key Device Manager already
 * shows ("Driver key" in Details) is enough.
 */
static NTSTATUS
AgxkmdStartGatesOpenRoot(PAGXKMD_DEVICE_CONTEXT Dev, ACCESS_MASK Access,
                         WDFKEY *Key)
{
    if (Dev == NULL || Dev->WdfDevice == NULL || Key == NULL)
        return STATUS_INVALID_PARAMETER;
    return WdfDeviceOpenRegistryKey(Dev->WdfDevice, PLUGPLAY_REGKEY_DRIVER,
                                    Access, WDF_NO_OBJECT_ATTRIBUTES, Key);
}

static NTSTATUS
AgxkmdStartGatesQueryUlong(WDFKEY Root, PCUNICODE_STRING Name, ULONG *Value)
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

VOID
AgxkmdStartGatesLoad(PAGXKMD_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(stageName,
                                 APPLE_AGX_GPU_MAX_INIT_STAGE_VALUE);
    DECLARE_CONST_UNICODE_STRING(stepName,
                                 APPLE_AGX_GPU_MAX_FIRMWARE_STEP_VALUE);
    WDFKEY key = NULL;
    ULONG maxStage = 0;
    ULONG maxStep = 0;
    BOOLEAN gatePresent = FALSE;
    BOOLEAN stepGatePresent = FALSE;
    NTSTATUS status;

    if (Dev == NULL)
        return;

    ntasi_agx_start_stage_gate_init(&Dev->StageGate, FALSE, 0);
    ntasi_agx_start_stage_gate_init(&Dev->FirmwareStepGate, FALSE, 0);

    status = AgxkmdStartGatesOpenRoot(Dev, KEY_READ, &key);
    if (NT_SUCCESS(status)) {
        if (NT_SUCCESS(AgxkmdStartGatesQueryUlong(key, &stageName,
                                                 &maxStage)))
            gatePresent = TRUE;
        if (NT_SUCCESS(AgxkmdStartGatesQueryUlong(key, &stepName, &maxStep)))
            stepGatePresent = TRUE;
        WdfRegistryClose(key);
    } else {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: cannot open the driver software key "
                   "(0x%08lx); diagnostic stage gates are INACTIVE for this "
                   "start\n", (ULONG)status);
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
 * Publish a positive liveness milestone.
 *
 * KMDF connects this device's interrupt AFTER EvtDeviceD0Entry returns, and
 * the 0.6.0.0 failure took the machine down after that point, so no callback
 * inside the start sequence can honestly claim the start worked. Surviving a
 * wall-clock interval with the interrupt live is useful evidence even though
 * it no longer controls a later start.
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
    devCtx->StartTelemetry.flags |=
        APPLE_AGX_GPU_TELEMETRY_FLAG_START_SETTLED;
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_START_SETTLED,
                         STATUS_SUCCESS);
}
