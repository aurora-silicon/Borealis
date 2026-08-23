/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Strict Windows adapter for the generated J414s GPU _DSD contract. */

#include "agxkmd.h"
#include <acpiioct.h>

#define AGXKMD_ACPI_OUTPUT_BYTES (64u * 1024u)
#define AGXKMD_ACPI_POOL_TAG 'DGXA'

/*
 * ntasp,preboot-handoff-present, read through the same strict _DSD path.
 *
 * DIAGNOSTIC ONLY. It is deliberately not a gate: the driver's calibration
 * validator reads the actual blob bytes, so a firmware that claimed 1 with
 * zeroed placeholders would still be caught. What this buys is the ability
 * to distinguish firmware's CLAIM from the measured content in a single
 * telemetry read, which is the difference between "Mu regressed" and "the
 * driver mis-mapped the aperture".
 */
NTSTATUS
AgxkmdAcpiReadPrebootHandoffPresent(_In_ WDFDEVICE Device,
                                    _Out_ uint32_t *Present)
{
    ACPI_EVAL_INPUT_BUFFER input;
    PACPI_EVAL_OUTPUT_BUFFER output = NULL;
    PVOID outputBuffer = NULL;
    WDF_MEMORY_DESCRIPTOR inputDescriptor;
    WDF_MEMORY_DESCRIPTOR outputDescriptor;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFMEMORY outputMemory = NULL;
    WDFIOTARGET target;
    size_t argumentOffset = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
    NTSTATUS status;
    int parseStatus;

    if (Device == NULL || Present == NULL)
        return STATUS_INVALID_PARAMETER;
    *Present = 0;

    RtlZeroMemory(&input, sizeof(input));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    input.MethodName[0] = '_';
    input.MethodName[1] = 'D';
    input.MethodName[2] = 'S';
    input.MethodName[3] = 'D';

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfMemoryCreate(&attributes, NonPagedPoolNx,
                             AGXKMD_ACPI_POOL_TAG,
                             AGXKMD_ACPI_OUTPUT_BYTES,
                             &outputMemory, &outputBuffer);
    if (!NT_SUCCESS(status))
        return status;
    output = (PACPI_EVAL_OUTPUT_BUFFER)outputBuffer;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, &input,
                                      sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_HANDLE(&outputDescriptor, outputMemory, NULL);
    target = WdfDeviceGetIoTarget(Device);
    status = WdfIoTargetSendIoctlSynchronously(
        target, NULL, IOCTL_ACPI_EVAL_METHOD, &inputDescriptor,
        &outputDescriptor, NULL, NULL);
    if (!NT_SUCCESS(status))
        goto Exit;

    if (output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        output->Length < argumentOffset ||
        output->Length > AGXKMD_ACPI_OUTPUT_BYTES ||
        output->Count == 0u) {
        status = STATUS_ACPI_INVALID_DATA;
        goto Exit;
    }

    parseStatus = ntasi_agx_dsd_parse_preboot_handoff_present(
        (const UCHAR *)outputBuffer + argumentOffset,
        output->Length - argumentOffset, output->Count, Present);
    /* An older firmware that does not publish the property is NOT an error
     * and must not be reported as "0"; STATUS_NOT_FOUND keeps "unknown"
     * distinguishable from "placeholders" in the telemetry record. */
    if (parseStatus == NTASI_AGX_DSD_OK)
        status = STATUS_SUCCESS;
    else if (parseStatus == NTASI_AGX_DSD_MISSING)
        status = STATUS_NOT_FOUND;
    else
        status = STATUS_ACPI_INVALID_DATA;

Exit:
    WdfObjectDelete(outputMemory);
    return status;
}

NTSTATUS
AgxkmdAcpiReadMaxFrequency(_In_ WDFDEVICE Device,
                           _Out_ uint32_t *MaxFrequencyKHz)
{
    ACPI_EVAL_INPUT_BUFFER input;
    PACPI_EVAL_OUTPUT_BUFFER output = NULL;
    PVOID outputBuffer = NULL;
    WDF_MEMORY_DESCRIPTOR inputDescriptor;
    WDF_MEMORY_DESCRIPTOR outputDescriptor;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFMEMORY outputMemory = NULL;
    WDFIOTARGET target;
    size_t argumentOffset = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
    NTSTATUS status;
    int parseStatus;

    if (Device == NULL || MaxFrequencyKHz == NULL)
        return STATUS_INVALID_PARAMETER;
    *MaxFrequencyKHz = 0;

    RtlZeroMemory(&input, sizeof(input));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    input.MethodName[0] = '_';
    input.MethodName[1] = 'D';
    input.MethodName[2] = 'S';
    input.MethodName[3] = 'D';

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfMemoryCreate(&attributes, NonPagedPoolNx,
                             AGXKMD_ACPI_POOL_TAG,
                             AGXKMD_ACPI_OUTPUT_BYTES,
                             &outputMemory, &outputBuffer);
    if (!NT_SUCCESS(status))
        return status;
    output = (PACPI_EVAL_OUTPUT_BUFFER)outputBuffer;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, &input,
                                      sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_HANDLE(&outputDescriptor, outputMemory, NULL);
    target = WdfDeviceGetIoTarget(Device);
    status = WdfIoTargetSendIoctlSynchronously(
        target, NULL, IOCTL_ACPI_EVAL_METHOD, &inputDescriptor,
        &outputDescriptor, NULL, NULL);
    if (!NT_SUCCESS(status))
        goto Exit;

    if (output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        output->Length < argumentOffset ||
        output->Length > AGXKMD_ACPI_OUTPUT_BYTES ||
        output->Count == 0u) {
        status = STATUS_ACPI_INVALID_DATA;
        goto Exit;
    }

    parseStatus = ntasi_agx_dsd_parse_max_frequency(
        (const UCHAR *)outputBuffer + argumentOffset,
        output->Length - argumentOffset, output->Count,
        MaxFrequencyKHz);
    status = parseStatus == NTASI_AGX_DSD_OK ?
        STATUS_SUCCESS : STATUS_ACPI_INVALID_DATA;

Exit:
    WdfObjectDelete(outputMemory);
    return status;
}
