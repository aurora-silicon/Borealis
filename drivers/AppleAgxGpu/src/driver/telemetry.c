/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- start telemetry writer.
 *
 * See AppleAgxGpuTelemetry.h for the record layout, why the stage enum is
 * append-only, and why this lives under PLUGPLAY_REGKEY_DRIVER rather than
 * PLUGPLAY_REGKEY_DEVICE.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

VOID
AgxkmdTelemetryInit(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev == NULL)
        return;
    RtlZeroMemory(&Dev->StartTelemetry, sizeof(Dev->StartTelemetry));
    RtlZeroMemory(&Dev->CompletionFailureTelemetry,
                  sizeof(Dev->CompletionFailureTelemetry));
    RtlZeroMemory(&Dev->CompletionApplyFailureTelemetry,
                  sizeof(Dev->CompletionApplyFailureTelemetry));
    (VOID)InterlockedExchange(&Dev->CompletionFailureClaimed, 0);
    (VOID)InterlockedExchange(&Dev->CompletionApplyFailureClaimed, 0);
    Dev->StartTelemetry.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    Dev->StartTelemetry.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    Dev->StartTelemetry.size = (uint32_t)sizeof(Dev->StartTelemetry);
    Dev->StartTelemetry.stage = (uint32_t)APPLE_AGX_GPU_STAGE_DEVICE_ADD;
    Dev->StartTelemetry.terminal_status = (int32_t)STATUS_PENDING;
    /* NOT zero: 0 is firmware saying "placeholders", which is a real and
     * different answer from "never sampled". */
    Dev->StartTelemetry.preboot_handoff_present =
        APPLE_AGX_GPU_HANDOFF_PRESENT_UNKNOWN;
}

/*
 * Record the translated interrupt descriptor verbatim.
 *
 * This is the evidence that decides whether the interrupt can legally be
 * handled at PASSIVE_LEVEL: KMDF connects a passive interrupt with
 * CONNECT_FULLY_SPECIFIED and Irql = SynchronizeIrql = PASSIVE_LEVEL, and
 * wdm.h requires SynchronizeIrql to be >= the interrupt's own IRQL. A
 * non-zero interrupt_level therefore rules passive handling out.
 *
 * Descriptor is allowed to be NULL: the record then carries the counts only,
 * and APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND stays clear, which is
 * itself a distinct and useful diagnosis.
 */
VOID
AgxkmdTelemetryRecordInterrupt(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor,
    ULONG MemoryCount,
    ULONG InterruptCount)
{
    if (Dev == NULL)
        return;
    Dev->StartTelemetry.memory_count = (uint32_t)MemoryCount;
    Dev->StartTelemetry.interrupt_count = (uint32_t)InterruptCount;
    Dev->StartTelemetry.interrupt_vector = 0;
    Dev->StartTelemetry.interrupt_level = 0;
    Dev->StartTelemetry.interrupt_flags = 0;
    Dev->StartTelemetry.interrupt_share_disposition = 0;
    Dev->StartTelemetry.interrupt_group = 0;
    Dev->StartTelemetry.interrupt_affinity = 0;
    Dev->StartTelemetry.flags &=
        ~(APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND |
          APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_MESSAGE |
          APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL |
          APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_SECONDARY |
          APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_EXCLUSIVE);
    if (Descriptor == NULL || Descriptor->Type != CmResourceTypeInterrupt)
        return;

    Dev->StartTelemetry.flags |= APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_FOUND;
    Dev->StartTelemetry.interrupt_vector =
        (uint32_t)Descriptor->u.Interrupt.Vector;
    Dev->StartTelemetry.interrupt_level =
        (uint32_t)Descriptor->u.Interrupt.Level;
    Dev->StartTelemetry.interrupt_flags = (uint32_t)Descriptor->Flags;
    Dev->StartTelemetry.interrupt_share_disposition =
        (uint32_t)Descriptor->ShareDisposition;
    /* u.Interrupt.Group only exists when NT_PROCESSOR_GROUPS is defined; the
     * cross-build does not define it, and on a single-group machine the
     * value is always 0 anyway. Keep the field so the record layout never
     * depends on a build flag. */
#if defined(NT_PROCESSOR_GROUPS)
    Dev->StartTelemetry.interrupt_group =
        (uint32_t)Descriptor->u.Interrupt.Group;
#else
    Dev->StartTelemetry.interrupt_group = 0;
#endif
    Dev->StartTelemetry.interrupt_affinity =
        (uint64_t)Descriptor->u.Interrupt.Affinity;
    if ((Descriptor->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0)
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_MESSAGE;
    if ((Descriptor->Flags & CM_RESOURCE_INTERRUPT_LATCHED) == 0)
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_LEVEL;
    if ((Descriptor->Flags & CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT) != 0)
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_SECONDARY;
    if (Descriptor->ShareDisposition == CmResourceShareDeviceExclusive)
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_EXCLUSIVE;
}

/*
 * Additive 32-bit sum over a mapped aperture.
 *
 * Deliberately NOT a CRC: the only question this has to answer offline is
 * "was every byte zero?", and a sum answers it with a single glance at a hex
 * dump while still being sensitive enough to notice two different boots'
 * blobs differing. It is also cheap enough to run once over the full 0x24000
 * bytes of hw_data_a + hw_data_b + globals at PASSIVE_LEVEL.
 */
static uint32_t
AgxkmdTelemetrySum(const VOID *Base, SIZE_T Length)
{
    const UCHAR *bytes = (const UCHAR *)Base;
    uint32_t sum = 0;
    SIZE_T i;

    if (bytes == NULL)
        return 0;
    for (i = 0; i < Length; i++)
        sum += bytes[i];
    return sum;
}

/*
 * The HwDataB layout probe (AXGT v7). READ-ONLY: measures the preboot
 * hw_data_b source blob at the DERIVED io_mappings/sgx_sram_ptr offsets so
 * the derivation becomes a measurement BEFORE any code writes 25 mapping
 * slots into a copy of this blob. See AppleAgxGpuTelemetry.h "READING THE
 * HWDATA-B LAYOUT PROBE BY HAND (v7)" for the predicted value of every
 * field, and cores/agx-hwdata-iomap-core/agx_hwdata_iomap.h for how the
 * offsets were derived from the m1n1 Rust builder's #[repr(C)] structs.
 *
 * Runs at PASSIVE_LEVEL over the driver's own read-only mapping. Every
 * field is gated by PROBE_SAMPLED so an unsampled zero can never be read
 * as a measured zero.
 */
_Static_assert(NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE ==
                   NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
               "iomap core and initdata core disagree on the HwDataB size");
static VOID
AgxkmdTelemetryProbeHwDataB(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct apple_agx_gpu_start_telemetry_v1 *t = &Dev->StartTelemetry;
    const UCHAR *bytes = (const UCHAR *)Dev->HwDataBBase;
    uint32_t flags = APPLE_AGX_GPU_HWDATA_B_PROBE_SAMPLED;

    if (bytes == NULL)
        return;
    t->hwdata_b_probe_flags = flags;
    if (Dev->HwDataBLength < NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE)
        return;
    flags |= APPLE_AGX_GPU_HWDATA_B_PROBE_LENGTH_OK;

    /* Anchors, unaligned-safe. */
    RtlCopyMemory(&t->hwdata_b_probe_qw0,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_QW0_OFF,
                  sizeof(t->hwdata_b_probe_qw0));
    RtlCopyMemory(&t->hwdata_b_probe_qw8,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_QW8_OFF,
                  sizeof(t->hwdata_b_probe_qw8));
    RtlCopyMemory(&t->hwdata_b_probe_ts_base,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_TS_BASE_OFF,
                  sizeof(t->hwdata_b_probe_ts_base));
    RtlCopyMemory(&t->hwdata_b_probe_sgx_sram_ptr,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_SGX_SRAM_PTR_OFF,
                  sizeof(t->hwdata_b_probe_sgx_sram_ptr));
    RtlCopyMemory(&t->hwdata_b_probe_chip_id,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF,
                  sizeof(t->hwdata_b_probe_chip_id));
    RtlCopyMemory(&t->hwdata_b_probe_base_clock_khz,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_BASE_CLOCK_KHZ_OFF,
                  sizeof(t->hwdata_b_probe_base_clock_khz));
    RtlCopyMemory(&t->hwdata_b_probe_power_sample_period,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_POWER_PERIOD_OFF,
                  sizeof(t->hwdata_b_probe_power_sample_period));

    /* Scans. */
    t->hwdata_b_probe_prefix_nonzero = 0;
    for (uint32_t off = NTASI_AGX_HWDATA_B_G14X_V13_5_ZERO_PREFIX_OFF;
         off < NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF; off++) {
        if (bytes[off] != 0)
            t->hwdata_b_probe_prefix_nonzero++;
    }
    t->hwdata_b_probe_iomap_nonzero = 0;
    for (uint32_t off = NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF;
         off < NTASI_AGX_HWDATA_B_G14X_V13_5_CHIP_ID_OFF; off++) {
        if (bytes[off] != 0)
            t->hwdata_b_probe_iomap_nonzero++;
    }
    t->hwdata_b_probe_slot_bitmap = 0;
    for (uint32_t slot = 0; slot < NTASI_AGX_IOMAP_MAX_ENTRIES; slot++) {
        const UCHAR *base = bytes +
                            NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF +
                            slot * NTASI_AGX_IOMAP_WIRE_SIZE;
        for (uint32_t i = 0; i < NTASI_AGX_IOMAP_WIRE_SIZE; i++) {
            if (base[i] != 0) {
                t->hwdata_b_probe_slot_bitmap |= 1u << slot;
                break;
            }
        }
    }
    t->hwdata_b_probe_first_nonzero = APPLE_AGX_GPU_HWDATA_B_PROBE_NO_NONZERO;
    for (uint32_t off = NTASI_AGX_HWDATA_B_G14X_V13_5_ZERO_PREFIX_OFF;
         off < NTASI_AGX_HWDATA_B_G14X_V13_5_SIZE; off++) {
        if (bytes[off] != 0) {
            t->hwdata_b_probe_first_nonzero = off;
            break;
        }
    }

    /* Raw windows, so every verdict above can be re-derived by hand. */
    RtlCopyMemory(t->hwdata_b_probe_window_640,
                  bytes + NTASI_AGX_HWDATA_B_G14X_V13_5_IO_MAPPINGS_OFF,
                  sizeof(t->hwdata_b_probe_window_640));
    RtlCopyMemory(t->hwdata_b_probe_window_958, bytes + 0x958u,
                  sizeof(t->hwdata_b_probe_window_958));

    if (t->hwdata_b_probe_chip_id == AGXKMD_CHIP_ID_T6020)
        flags |= APPLE_AGX_GPU_HWDATA_B_PROBE_CHIP_ANCHOR_OK;
    if (t->hwdata_b_probe_iomap_nonzero == 0)
        flags |= APPLE_AGX_GPU_HWDATA_B_PROBE_WINDOW_ZERO;
    t->hwdata_b_probe_flags = flags;

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleAgxGpu: HwDataB probe flags=0x%x chip@0x968=0x%x "
               "iomap_nonzero=%u first_nonzero=0x%x\n",
               t->hwdata_b_probe_flags, t->hwdata_b_probe_chip_id,
               t->hwdata_b_probe_iomap_nonzero,
               t->hwdata_b_probe_first_nonzero);
}

/*
 * Measure the three published calibration apertures, and separately record
 * firmware's own claim about them.
 *
 * These two facts are kept apart on purpose. Mu's AcpiPlatform.c publishes
 * ntasp,preboot-handoff-present = 0 when it backs hw_data_a/hw_data_b/
 * globals with zero-filled EfiReservedMemoryType placeholders, and = 1 when
 * the live ADT carried the real m1n1 preboot handoff. Recording the claim
 * AND the measurement means a single telemetry read distinguishes:
 *
 *   claim 0 + all-zero  -> firmware placeholders, exactly as advertised
 *   claim 1 + all-zero  -> firmware or m1n1 regressed; the blobs are absent
 *                          despite the promise
 *   claim 0 + non-zero  -> the driver is reading something that is not the
 *                          published placeholder aperture
 *   claim 1 + non-zero  -> m1n1 published the preboot handoff and Mu resolved
 *                          it from the live ADT. This is NOT by itself
 *                          evidence that the blobs are USABLE: a non-zero
 *                          checksum is satisfied just as well by initdata
 *                          generated for another GPU variant or firmware
 *                          version. Only calibration_rc == 0, i.e.
 *                          ntasi_agx_initdata_g14x_v13_5_handoff_validate()
 *                          accepting the stamp, says that.
 *   absent (0xffffffff) -> an older Mu that predates the property
 *
 * Called once, from PrepareHardware, after all eight mappings exist.
 */
VOID
AgxkmdTelemetryRecordHandoff(PAGXKMD_DEVICE_CONTEXT Dev, WDFDEVICE Device)
{
    uint32_t present = 0;
    NTSTATUS status;

    if (Dev == NULL)
        return;

    Dev->StartTelemetry.handoff_flags = APPLE_AGX_GPU_HANDOFF_SAMPLED;
    Dev->StartTelemetry.preboot_handoff_present =
        APPLE_AGX_GPU_HANDOFF_PRESENT_UNKNOWN;

    Dev->StartTelemetry.hwdata_a_length = (uint32_t)Dev->HwDataALength;
    Dev->StartTelemetry.hwdata_b_length = (uint32_t)Dev->HwDataBLength;
    Dev->StartTelemetry.globals_length = (uint32_t)Dev->HwGlobalsLength;

    if (Dev->HwDataABase != NULL) {
        Dev->StartTelemetry.handoff_flags |=
            APPLE_AGX_GPU_HANDOFF_HWDATA_A_MAPPED;
        Dev->StartTelemetry.hwdata_a_checksum =
            AgxkmdTelemetrySum(Dev->HwDataABase, Dev->HwDataALength);
        if (Dev->StartTelemetry.hwdata_a_checksum != 0)
            Dev->StartTelemetry.handoff_flags |=
                APPLE_AGX_GPU_HANDOFF_HWDATA_A_NONZERO;
    }
    if (Dev->HwDataBBase != NULL) {
        Dev->StartTelemetry.handoff_flags |=
            APPLE_AGX_GPU_HANDOFF_HWDATA_B_MAPPED;
        Dev->StartTelemetry.hwdata_b_checksum =
            AgxkmdTelemetrySum(Dev->HwDataBBase, Dev->HwDataBLength);
        if (Dev->StartTelemetry.hwdata_b_checksum != 0)
            Dev->StartTelemetry.handoff_flags |=
                APPLE_AGX_GPU_HANDOFF_HWDATA_B_NONZERO;
        AgxkmdTelemetryProbeHwDataB(Dev);
    }
    if (Dev->HwGlobalsBase != NULL) {
        Dev->StartTelemetry.handoff_flags |=
            APPLE_AGX_GPU_HANDOFF_GLOBALS_MAPPED;
        Dev->StartTelemetry.globals_checksum =
            AgxkmdTelemetrySum(Dev->HwGlobalsBase, Dev->HwGlobalsLength);
        if (Dev->StartTelemetry.globals_checksum != 0)
            Dev->StartTelemetry.handoff_flags |=
                APPLE_AGX_GPU_HANDOFF_GLOBALS_NONZERO;
    }

    status = AgxkmdAcpiReadPrebootHandoffPresent(Device, &present);
    Dev->StartTelemetry.preboot_handoff_status = (int32_t)status;
    if (NT_SUCCESS(status)) {
        Dev->StartTelemetry.preboot_handoff_present = present;
        Dev->StartTelemetry.handoff_flags |= APPLE_AGX_GPU_HANDOFF_DSD_READ;
    } else {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
                   "AppleAgxGpu: ntasp,preboot-handoff-present not readable "
                   "(0x%08lx); recording UNKNOWN, not 0\n", (ULONG)status);
    }

    AgxkmdPublishStartTelemetry(Dev);
}

/*
 * Advance the stage watermark and publish.
 *
 * `stage` is a watermark, never a cursor: it only ever moves forward within
 * one start attempt, so a late failure cannot erase the evidence that an
 * earlier stage was reached. Status is always overwritten -- the LAST status
 * is the interesting one.
 */
VOID
AgxkmdTelemetryStage(PAGXKMD_DEVICE_CONTEXT Dev,
                      enum apple_agx_gpu_stage Stage, NTSTATUS Status)
{
    if (Dev == NULL)
        return;
    if ((uint32_t)Stage > Dev->StartTelemetry.stage)
        Dev->StartTelemetry.stage = (uint32_t)Stage;
    Dev->StartTelemetry.terminal_status = (int32_t)Status;

    switch (Stage) {
    case APPLE_AGX_GPU_STAGE_RESOURCES_COLLECTED:
        Dev->StartTelemetry.resource_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_INTERRUPT_VETTED:
        Dev->StartTelemetry.interrupt_vet_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_CARVEOUTS_VERIFIED:
        Dev->StartTelemetry.carveout_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_DSD_EVALUATED:
        Dev->StartTelemetry.dsd_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_APERTURES_MAPPED:
        Dev->StartTelemetry.map_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_PREPARE_COMPLETE:
        Dev->StartTelemetry.prepare_status = (int32_t)Status;
        if (NT_SUCCESS(Status))
            Dev->StartTelemetry.flags |=
                APPLE_AGX_GPU_TELEMETRY_FLAG_PREPARE_SUCCEEDED;
        break;
    case APPLE_AGX_GPU_STAGE_POWER_UP:
        Dev->StartTelemetry.power_up_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED:
        Dev->StartTelemetry.identity_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED:
        Dev->StartTelemetry.firmware_status = (int32_t)Status;
        break;
    case APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN:
        Dev->StartTelemetry.power_down_status = (int32_t)Status;
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_FAIL_OPEN_TAKEN;
        break;
    case APPLE_AGX_GPU_STAGE_POWER_COMMITTED:
        Dev->StartTelemetry.power_commit_status = (int32_t)Status;
        if (NT_SUCCESS(Status))
            Dev->StartTelemetry.flags |=
                APPLE_AGX_GPU_TELEMETRY_FLAG_POWER_COMMITTED;
        break;
    case APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED:
        Dev->StartTelemetry.d0_entry_status = (int32_t)Status;
        if (NT_SUCCESS(Status))
            Dev->StartTelemetry.flags |=
                APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED;
        break;
    case APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED:
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_CONNECTED;
        break;
    case APPLE_AGX_GPU_STAGE_NONE:
    case APPLE_AGX_GPU_STAGE_DEVICE_ADD:
    case APPLE_AGX_GPU_STAGE_PREPARE_ENTERED:
    case APPLE_AGX_GPU_STAGE_D0_ENTERED:
    default:
        break;
    }
    AgxkmdPublishStartTelemetry(Dev);
}

/*
 * Record a failing EvtDeviceD0Entry return.
 *
 * D0Entry's own return value is the thing KMDF is about to destroy, so it is
 * stored in d0_entry_status on EVERY exit -- success and failure alike -- and
 * the D0ENTRY_SUCCEEDED flag is only set for the success case.
 */
VOID
AgxkmdTelemetryD0EntryFailed(PAGXKMD_DEVICE_CONTEXT Dev,
                              enum apple_agx_gpu_stage Stage,
                              NTSTATUS Status)
{
    if (Dev == NULL)
        return;
    AgxkmdTelemetryStage(Dev, Stage, Status);
    Dev->StartTelemetry.d0_entry_status = (int32_t)Status;
    Dev->StartTelemetry.terminal_status = (int32_t)Status;
    Dev->StartTelemetry.flags &=
        ~APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED;
    AgxkmdPublishStartTelemetry(Dev);
    AgxkmdPublishFirstFailureTelemetry(Dev);
}

VOID
AgxkmdPublishFirstFailureTelemetry(PAGXKMD_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(
        valueName, APPLE_AGX_GPU_FIRST_FAILURE_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    if (Dev == NULL || Dev->WdfDevice == NULL ||
        KeGetCurrentIrql() > PASSIVE_LEVEL)
        return;

    status = WdfDeviceOpenRegistryKey(Dev->WdfDevice,
                                      PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: first-failure telemetry NOT published: "
                   "cannot open driver key (0x%08lx)\n", (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(Dev->StartTelemetry),
                                    &Dev->StartTelemetry);
    if (!NT_SUCCESS(status))
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: first-failure telemetry write failed "
                   "(0x%08lx)\n", (ULONG)status);
    else {
        HANDLE rawHandle = WdfRegistryWdmGetHandle(key);

        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }
    WdfRegistryClose(key);
}

VOID
AgxkmdPublishCompletionFailureTelemetry(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct apple_agx_gpu_completion_failure_v1 *Failure)
{
    DECLARE_CONST_UNICODE_STRING(
        valueName, APPLE_AGX_GPU_COMPLETION_FAILURE_TELEMETRY_VALUE);
    struct apple_agx_gpu_completion_failure_v1 *record;
    WDFKEY key;
    NTSTATUS status;

    /* The completion work item is PASSIVE_LEVEL. Refuse any future caller
     * that weakens that contract: registry operations can block. */
    if (Dev == NULL || Failure == NULL || Dev->WdfDevice == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(
            &Dev->CompletionFailureClaimed, 1, 0) != 0)
        return;

    record = &Dev->CompletionFailureTelemetry;
    RtlCopyMemory(record, Failure, sizeof(*record));
    record->signature = APPLE_AGX_GPU_COMPLETION_FAILURE_SIGNATURE;
    record->version = APPLE_AGX_GPU_COMPLETION_FAILURE_VERSION;
    record->size = (uint32_t)sizeof(*record);
    record->generation = 0;
    record->valid = 0;
    KeMemoryBarrier();
    (VOID)InterlockedExchange((volatile LONG *)&record->generation, 1);
    KeMemoryBarrier();
    /* Valid is the reader's licence and is therefore always published last. */
    (VOID)InterlockedExchange((volatile LONG *)&record->valid, 1);

    status = WdfDeviceOpenRegistryKey(Dev->WdfDevice,
                                      PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: completion-failure telemetry NOT published: "
                   "cannot open driver key (0x%08lx)\n", (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(*record), record);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: completion-failure telemetry write failed "
                   "(0x%08lx)\n", (ULONG)status);
    } else {
        HANDLE rawHandle = WdfRegistryWdmGetHandle(key);

        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }
    WdfRegistryClose(key);
}

VOID
AgxkmdPublishCompletionApplyFailureTelemetry(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct apple_agx_gpu_completion_apply_failure_v1 *Failure)
{
    DECLARE_CONST_UNICODE_STRING(
        valueName, APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_TELEMETRY_VALUE);
    struct apple_agx_gpu_completion_apply_failure_v1 *record;
    WDFKEY key;
    NTSTATUS status;

    /* Captured under SubmissionLock, published only after returning to the
     * PASSIVE completion work item. Registry I/O never occurs under a spinlock. */
    if (Dev == NULL || Failure == NULL || Dev->WdfDevice == NULL ||
        Failure->failure_stage ==
            APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_NONE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(
            &Dev->CompletionApplyFailureClaimed, 1, 0) != 0)
        return;

    record = &Dev->CompletionApplyFailureTelemetry;
    RtlCopyMemory(record, Failure, sizeof(*record));
    record->signature = APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_SIGNATURE;
    record->version = APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_VERSION;
    record->size = (uint32_t)sizeof(*record);
    record->generation = 0;
    record->valid = 0;
    KeMemoryBarrier();
    (VOID)InterlockedExchange((volatile LONG *)&record->generation, 1);
    KeMemoryBarrier();
    (VOID)InterlockedExchange((volatile LONG *)&record->valid, 1);

    status = WdfDeviceOpenRegistryKey(Dev->WdfDevice,
                                      PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: completion-apply detail NOT published: "
                   "cannot open driver key (0x%08lx)\n", (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(*record), record);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: completion-apply detail write failed "
                   "(0x%08lx)\n", (ULONG)status);
    } else {
        HANDLE rawHandle = WdfRegistryWdmGetHandle(key);

        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }
    WdfRegistryClose(key);
}

VOID
AgxkmdPublishStartTelemetry(PAGXKMD_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_AGX_GPU_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    if (Dev == NULL || Dev->WdfDevice == NULL)
        return;

    /*
     * This function opens and writes the driver software key, which is
     * PASSIVE_LEVEL-only and reaches PAGED pool. Declining is a lost record;
     * proceeding at DISPATCH_LEVEL is a bugcheck that destroys the record AND
     * the machine. Note the counter is NOT advanced on this path, so a
     * declined publish cannot be mistaken for one that happened.
     */
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: start telemetry NOT published: called at "
                   "IRQL %u, not PASSIVE_LEVEL. Refusing the registry write "
                   "instead of bugchecking. THIS IS A DRIVER DEFECT.\n",
                   (ULONG)KeGetCurrentIrql());
        return;
    }

    Dev->StartTelemetry.publish_count++;
    Dev->StartTelemetry.signature = APPLE_AGX_GPU_TELEMETRY_SIGNATURE;
    Dev->StartTelemetry.version = APPLE_AGX_GPU_TELEMETRY_VERSION;
    Dev->StartTelemetry.size = (uint32_t)sizeof(Dev->StartTelemetry);

    /* Live device facts, refreshed on every publish so the record never
     * describes a stale mixture of two different attempts. */
    Dev->StartTelemetry.max_frequency_khz = Dev->MaxFrequencyKHz;

    /*
     * The power-up forensic block. AgxkmdPowerUp() rewrites Dev->GpuPowerTrace
     * from scratch on every attempt, so this is always the LAST attempt --
     * matching how terminal_status behaves -- and never a mixture.
     */
    Dev->StartTelemetry.power_up_step = Dev->GpuPowerTrace.step;
    Dev->StartTelemetry.power_up_rc = Dev->GpuPowerTrace.rc;
    Dev->StartTelemetry.pmgr_gpx = Dev->GpuPowerTrace.gpx;
    Dev->StartTelemetry.pmgr_afr = Dev->GpuPowerTrace.afr;
    Dev->StartTelemetry.pmgr_afr_after_min = Dev->GpuPowerTrace.afr_after_min;
    Dev->StartTelemetry.pmgr_gfx = Dev->GpuPowerTrace.gfx;
    Dev->StartTelemetry.pmgr_observed = Dev->GpuPowerTrace.observed;
    Dev->StartTelemetry.pmgr_poll_us = Dev->GpuPowerTrace.poll_us;
    /* Where the PMGR subrange was derived, so the three registers above can
     * be trusted (or convicted) without a second boot. */
    Dev->StartTelemetry.pmgr_offset = (uint32_t)NTASI_AGX_T6020_PMGR_OFFSET;
    Dev->StartTelemetry.pmgr_length = (uint32_t)Dev->PmgrLength;

    /* Bytes 224..239 are frozen legacy ABI from the retired persistent start
     * refusal mechanism. Keep them zero so a new record can never look armed
     * or refused to an older decoder. */
    Dev->StartTelemetry.start_guard_flags = 0u;
    Dev->StartTelemetry.start_guard_attempts = 0u;
    Dev->StartTelemetry.start_guard_unclean = 0u;
    Dev->StartTelemetry.start_guard_refusals = 0u;
    Dev->StartTelemetry.start_guard_status = 0;
    Dev->StartTelemetry.stage_gate_present = Dev->StageGate.present ? 1u : 0u;
    Dev->StartTelemetry.stage_gate_max_stage = Dev->StageGate.max_stage;
    Dev->StartTelemetry.mailbox_interrupt_created =
        Dev->MailboxInterrupt != NULL ? 1u : 0u;
    if (Dev->MailboxInterrupt != NULL)
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED;
    else
        Dev->StartTelemetry.flags &=
            ~APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED;

    Dev->StartTelemetry.asc_cpu_started = Dev->AscCpuStarted ? 1u : 0u;
    Dev->StartTelemetry.rtkit_initialized = Dev->RtkitInitialized ? 1u : 0u;
    Dev->StartTelemetry.kernel_uat_ready = Dev->KernelUatReady ? 1u : 0u;
    Dev->StartTelemetry.initdata_published =
        Dev->InitdataPublishedToFirmware ? 1u : 0u;
    if (Dev->FirmwareBooted)
        Dev->StartTelemetry.flags |=
            APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_BOOTED;
    else
        Dev->StartTelemetry.flags &=
            ~APPLE_AGX_GPU_TELEMETRY_FLAG_FIRMWARE_BOOTED;

    /*
     * PLUGPLAY_REGKEY_DRIVER, NOT PLUGPLAY_REGKEY_DEVICE. The device key is
     * where an earlier driver in this project (AppleDisplay) wrote its
     * equivalent record; the open failed, the failure hit a bare `return;`,
     * and the telemetry silently never landed -- see
     * drivers/AppleBcmWifi/AppleBcmWifiTelemetry.h, which documents that
     * defect. Both failure paths below are logged rather than swallowed.
     */
    status = WdfDeviceOpenRegistryKey(Dev->WdfDevice, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: start telemetry NOT published: cannot open "
                   "the driver software key (0x%08lx); stage=%lu "
                   "status=0x%08lx\n",
                   (ULONG)status, (ULONG)Dev->StartTelemetry.stage,
                   (ULONG)Dev->StartTelemetry.terminal_status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(Dev->StartTelemetry),
                                    &Dev->StartTelemetry);
    if (!NT_SUCCESS(status))
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: start telemetry NOT published: "
                   "WdfRegistryAssignValue failed (0x%08lx)\n",
                   (ULONG)status);
    else
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
                   "AppleAgxGpu: start telemetry stage=%lu status=0x%08lx "
                   "flags=0x%08lx irq vector=%lu level=%lu flags=0x%lx | "
                   "pmgr step=%lu rc=%ld gpx=0x%08lx afr=0x%08lx "
                   "afr'=0x%08lx gfx=0x%08lx | handoff flags=0x%08lx "
                   "dsd=%lu sums=%lu/%lu/%lu\n",
                   (ULONG)Dev->StartTelemetry.stage,
                   (ULONG)Dev->StartTelemetry.terminal_status,
                   (ULONG)Dev->StartTelemetry.flags,
                   (ULONG)Dev->StartTelemetry.interrupt_vector,
                   (ULONG)Dev->StartTelemetry.interrupt_level,
                   (ULONG)Dev->StartTelemetry.interrupt_flags,
                   (ULONG)Dev->StartTelemetry.power_up_step,
                   (LONG)Dev->StartTelemetry.power_up_rc,
                   (ULONG)Dev->StartTelemetry.pmgr_gpx,
                   (ULONG)Dev->StartTelemetry.pmgr_afr,
                   (ULONG)Dev->StartTelemetry.pmgr_afr_after_min,
                   (ULONG)Dev->StartTelemetry.pmgr_gfx,
                   (ULONG)Dev->StartTelemetry.handoff_flags,
                   (ULONG)Dev->StartTelemetry.preboot_handoff_present,
                   (ULONG)Dev->StartTelemetry.hwdata_a_checksum,
                   (ULONG)Dev->StartTelemetry.hwdata_b_checksum,
                   (ULONG)Dev->StartTelemetry.globals_checksum);

    /*
     * Flush. A start failure is frequently followed by the user power-cycling
     * the machine before the registry lazy-writer runs, and an unflushed
     * record is exactly as useless as no record at all.
     */
    {
        HANDLE rawHandle = WdfRegistryWdmGetHandle(key);

        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }
    WdfRegistryClose(key);
}
