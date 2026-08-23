/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- GET_PARAMS / GET_TIME. See ../../README.md SS4
 * "Object model" (these two ioctls are the only ones with no object-table
 * effect at all -- pure queries).
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

#define AGXKMD_SGX_ID_VERSION 0xd04000u
#define AGXKMD_SGX_ID_COUNTS_1 0xd04010u
#define AGXKMD_SGX_ID_COUNTS_2 0xd04014u
#define AGXKMD_SGX_CORE_MASKS_G14X 0xe01500u
#define AGXKMD_ARM64_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)

static volatile ULONG *
AgxkmdSgxRegister(PAGXKMD_DEVICE_CONTEXT Dev, SIZE_T Offset)
{
    if (Dev == NULL || Dev->SgxBase == NULL ||
        Dev->SgxLength < sizeof(ULONG) ||
        Offset > Dev->SgxLength - sizeof(ULONG))
        return NULL;
    return (volatile ULONG *)(Dev->SgxBase + Offset);
}

static NTSTATUS
AgxkmdParamsRefresh(PAGXKMD_DEVICE_CONTEXT Dev)
{
    int rc;

    Dev->MeasuredParamsValid = FALSE;
    if (!Dev->GpuIdentityValid || !Dev->MaxFrequencyValid)
        return STATUS_DEVICE_NOT_READY;
    rc = agxkmd_t6020_params_measured(
        &Dev->GpuIdRegisters, Dev->MaxFrequencyKHz,
        false, &Dev->MeasuredParams);
    if (rc != AGXKMD_T6020_ID_OK) {
        RtlZeroMemory(&Dev->MeasuredParams, sizeof(Dev->MeasuredParams));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Dev->MeasuredParamsValid = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdParamsMeasureIdentity(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct agxkmd_t6020_identity identity;
    volatile ULONG *reg;
    int rc;

    if (Dev == NULL || !Dev->HardwarePresent || Dev->SgxBase == NULL ||
        Dev->SgxLength < AGXKMD_SGX_CORE_MASKS_G14X +
                             3u * sizeof(uint32_t))
        return STATUS_DEVICE_NOT_READY;
    Dev->GpuIdentityValid = FALSE;
    Dev->MeasuredParamsValid = FALSE;
    reg = AgxkmdSgxRegister(Dev, AGXKMD_SGX_ID_VERSION);
    if (reg == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Dev->GpuIdRegisters.id_version = READ_REGISTER_ULONG(reg);
    reg = AgxkmdSgxRegister(Dev, AGXKMD_SGX_ID_COUNTS_1);
    if (reg == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Dev->GpuIdRegisters.id_counts_1 = READ_REGISTER_ULONG(reg);
    reg = AgxkmdSgxRegister(Dev, AGXKMD_SGX_ID_COUNTS_2);
    if (reg == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Dev->GpuIdRegisters.id_counts_2 = READ_REGISTER_ULONG(reg);
    for (uint32_t i = 0; i < 3u; i++) {
        reg = AgxkmdSgxRegister(
            Dev, AGXKMD_SGX_CORE_MASKS_G14X + i * sizeof(uint32_t));
        if (reg == NULL) {
            RtlZeroMemory(&Dev->GpuIdRegisters,
                          sizeof(Dev->GpuIdRegisters));
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Dev->GpuIdRegisters.core_masks_g14x[i] = READ_REGISTER_ULONG(reg);
    }
    rc = agxkmd_t6020_identity_decode(&Dev->GpuIdRegisters, &identity);
    if (rc != AGXKMD_T6020_ID_OK) {
        RtlZeroMemory(&Dev->GpuIdRegisters, sizeof(Dev->GpuIdRegisters));
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Dev->GpuIdentityValid = TRUE;
    if (!Dev->MaxFrequencyValid)
        return STATUS_SUCCESS;
    return AgxkmdParamsRefresh(Dev);
}

NTSTATUS
AgxkmdParamsSetMaxFrequency(PAGXKMD_DEVICE_CONTEXT Dev,
                             uint32_t MaxFrequencyKHz)
{
    if (Dev == NULL || MaxFrequencyKHz == 0)
        return STATUS_INVALID_PARAMETER;
    Dev->MaxFrequencyKHz = MaxFrequencyKHz;
    Dev->MaxFrequencyValid = TRUE;
    if (!Dev->GpuIdentityValid)
        return STATUS_SUCCESS;
    return AgxkmdParamsRefresh(Dev);
}

NTSTATUS
AgxkmdIoctlGetParams(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_get_params *args;
    struct ntasi_kmd_uapi_params_global out;
    NTSTATUS status;
    SIZE_T copyLen;
    size_t len;
    int source;

    UNREFERENCED_PARAMETER(FileCtx);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_get_params(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * PUBLISH THE MEASURED IDENTITY WHENEVER ONE EXISTS -- FIRMWARE STATE IS
     * NOT PART OF THIS DECISION.
     *
     * Until 0.8.24.0 this gated on Dev->FirmwareBooted, so a device that had
     * measured its own identity perfectly still answered with the provisional
     * record whenever firmware boot had failed. On the live J414s that is the
     * ONLY case that occurs: AgxkmdEvtDeviceD0Entry measures identity at stage
     * 11 and fails the start if it cannot, then boots firmware at stage 12 and
     * fails OPEN if it cannot. So the driver held a complete, correct T6020
     * topology and published num_clusters_total = 0 anyway.
     *
     * Nothing downstream survives that. Mesa's agx_chip_from_params()
     * (src/asahi/lib/agx_chip.c:9-25, pinned commit 47c7d2f) selects the
     * command-stream architecture from gpu_generation plus num_clusters_total
     * and returns AGX_CHIP_UNKNOWN for zero clusters; agx_open_device()
     * (src/asahi/lib/agx_device.c:544-557) then prints "Unsupported Apple GPU
     * architecture" and refuses the device, which is why Honeykrisp enumerated
     * zero VkPhysicalDevices with no error.
     *
     * Generation, variant, revision, clusters, cores, core masks and maximum
     * frequency are fuse and board facts: they come from the powered SGX
     * identity block (AgxkmdParamsMeasureIdentity) and the ACPI _DSD, not from
     * the firmware coprocessor. Linux Asahi publishes exactly these fields
     * straight out of its decoded GpuIdConfig, with no firmware predicate
     * (drivers/gpu/drm/asahi/file.rs:304-330). Ioctls that DO need a live
     * firmware peer keep their own gates -- QUEUE_CREATE reaches
     * AgxkmdHeapTransactionPrepare's !Dev->KernelUatReady refusal (heap.c:272)
     * and SUBMIT re-checks MeasuredParamsValid itself (submit.c:631).
     *
     * The original fail-closed intent is preserved, not dropped: a live
     * firmware instance must never see the provisional identity. That is now
     * expressed as "if firmware is booted, the publication MUST be measured",
     * which is the invariant that was actually wanted.
     */
    source = agxkmd_t6020_params_publish(
        Dev->MeasuredParamsValid ? true : false, &Dev->MeasuredParams, &out);
    if (Dev->FirmwareBooted && source != AGXKMD_T6020_PARAMS_MEASURED) {
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return STATUS_NOT_SUPPORTED;
    }
    copyLen = args->size < sizeof(out) ? (SIZE_T)args->size : sizeof(out);
    status = AgxkmdCopyOutToUser((PVOID)(uintptr_t)args->pointer, &out, copyLen);
    if (NT_SUCCESS(status) && source != AGXKMD_T6020_PARAMS_MEASURED) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAgxGpu: GET_PARAMS returned provisional T6020 identity; "
                   "fused/runtime fields are zero (identity=%u frequency=%u "
                   "measured=%u). A Vulkan ICD will refuse this device.\n",
                   (ULONG)Dev->GpuIdentityValid,
                   (ULONG)Dev->MaxFrequencyValid,
                   (ULONG)Dev->MeasuredParamsValid);
    }
    WdfRequestComplete(Request, status);
    return status;
}

NTSTATUS
AgxkmdIoctlGetTime(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx, WDFREQUEST Request)
{
    struct ntasi_kmd_uapi_get_time *args;
    uint64_t rawCounter;
    uint64_t timestampNs;
    NTSTATUS status;
    size_t len;

    UNREFERENCED_PARAMETER(Dev);
    UNREFERENCED_PARAMETER(FileCtx);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*args), (PVOID *)&args, &len);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }

    if (agxkmd_validate_get_time(args) != AGXKMD_OK) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    /* Linux Asahi reads the architectural physical counter, not SGX MMIO.
     * T6020's source-pinned 24-MHz base clock reduces exactly to 125/3 ns
     * per tick. The portable helper preserves the floor result without an
     * overflowing raw*125 intermediate. */
    if ((uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0) !=
        NTASI_AGX_T6020_COUNTER_HZ) {
        WdfRequestComplete(Request, STATUS_DEVICE_CONFIGURATION_ERROR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    rawCounter = (uint64_t)_ReadStatusReg(AGXKMD_ARM64_CNTPCT_EL0);
    if (ntasi_agx_t6020_ticks_to_ns(rawCounter, &timestampNs) !=
        NTASI_AGX_TIME_OK) {
        WdfRequestComplete(Request, STATUS_INTEGER_OVERFLOW);
        return STATUS_INTEGER_OVERFLOW;
    }
    args->gpu_timestamp = timestampNs;
    WdfRequestSetInformation(Request, sizeof(*args));
    WdfRequestComplete(Request, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}
