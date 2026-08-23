/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "AppleBcmInterruptDiag.h"

#define IRQ_LOG(_prefix, _level, _format, ...)                                \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "%s(irq): " _format, (_prefix), \
               __VA_ARGS__)

VOID
AppleBcmInterruptDiagReadPolicy(WDFDEVICE Device, PCSTR Prefix,
                                PAPPLE_BCM_INTERRUPT_FACTS Facts)
{
    DECLARE_CONST_UNICODE_STRING(interruptManagement, L"Interrupt Management");
    DECLARE_CONST_UNICODE_STRING(msiProperties,
                                 L"MessageSignaledInterruptProperties");
    DECLARE_CONST_UNICODE_STRING(msiSupported, L"MSISupported");
    DECLARE_CONST_UNICODE_STRING(messageNumberLimit, L"MessageNumberLimit");
    WDFKEY hardwareKey = NULL;
    WDFKEY managementKey = NULL;
    WDFKEY propertiesKey = NULL;
    ULONG value = 0;
    NTSTATUS status;

    if (Facts == NULL)
        return;

    /*
     * PLUGPLAY_REGKEY_DEVICE is the devnode's "Device Parameters" key, which
     * is exactly what HKR resolves to inside an INF's [<Install>.NT.HW]
     * section -- and therefore exactly where the PCI bus driver looks for
     * MSISupported. Any other key would answer a different question.
     */
    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &hardwareKey);
    if (!NT_SUCCESS(status)) {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL,
                "gate1-policy status=0x%08lx the device hardware key could not "
                "be opened, so whether this devnode carries MSISupported is "
                "unknown\n",
                status);
        return;
    }

    status = WdfRegistryOpenKey(hardwareKey, &interruptManagement, KEY_READ,
                                WDF_NO_OBJECT_ATTRIBUTES, &managementKey);
    if (NT_SUCCESS(status))
        status = WdfRegistryOpenKey(managementKey, &msiProperties, KEY_READ,
                                    WDF_NO_OBJECT_ATTRIBUTES, &propertiesKey);
    if (!NT_SUCCESS(status)) {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL,
                "gate1-policy CLOSED status=0x%08lx this devnode has no "
                "\"Interrupt Management\\MessageSignaledInterruptProperties\" "
                "key. The INF's [Device_InterruptPolicy] AddReg did not apply "
                "to the install section that actually matched this device, so "
                "pci.sys was never told this function may use MSI. Re-check "
                "which [*_Install.NT.HW] section matched and reinstall\n",
                status);
        goto Cleanup;
    }
    Facts->PolicyKeyPresent = TRUE;

    if (NT_SUCCESS(WdfRegistryQueryULong(propertiesKey, &msiSupported,
                                         &value))) {
        Facts->PolicyMsiSupportedPresent = TRUE;
        Facts->PolicyMsiSupported = value;
    }
    if (NT_SUCCESS(WdfRegistryQueryULong(propertiesKey, &messageNumberLimit,
                                         &value))) {
        Facts->PolicyMessageLimitPresent = TRUE;
        Facts->PolicyMessageLimit = value;
    }

    if (!Facts->PolicyMsiSupportedPresent) {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL, "%s",
                "gate1-policy CLOSED the MessageSignaledInterruptProperties "
                "key exists but carries no MSISupported value\n");
    } else if (Facts->PolicyMsiSupported == 0) {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL, "%s",
                "gate1-policy CLOSED MSISupported is 0 on this devnode; "
                "pci.sys will never offer a message interrupt here\n");
    } else {
        IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                "gate1-policy OPEN MSISupported=%lu MessageNumberLimit=%s%lu\n",
                Facts->PolicyMsiSupported,
                Facts->PolicyMessageLimitPresent ? "" : "absent:",
                Facts->PolicyMessageLimit);
    }

Cleanup:
    if (propertiesKey != NULL)
        WdfRegistryClose(propertiesKey);
    if (managementKey != NULL)
        WdfRegistryClose(managementKey);
    WdfRegistryClose(hardwareKey);
}

static PCSTR
AppleBcmInterruptDiagResourceTypeName(UCHAR Type)
{
    switch (Type) {
    case CmResourceTypePort:
        return "port";
    case CmResourceTypeInterrupt:
        return "interrupt";
    case CmResourceTypeMemory:
        return "memory";
    case CmResourceTypeDma:
        return "dma";
    case CmResourceTypeDeviceSpecific:
        return "device-specific";
    case CmResourceTypeBusNumber:
        return "bus-number";
    case CmResourceTypeMemoryLarge:
        return "memory-large";
    case CmResourceTypeConnection:
        return "connection";
    default:
        return "other";
    }
}

VOID
AppleBcmInterruptDiagDescribeResources(WDFCMRESLIST ResourcesRaw,
                                       WDFCMRESLIST ResourcesTranslated,
                                       PCSTR Prefix,
                                       PAPPLE_BCM_INTERRUPT_FACTS Facts)
{
    ULONG rawCount;
    ULONG translatedCount;
    ULONG index;

    if (Facts == NULL)
        return;

    rawCount = ResourcesRaw != NULL ? WdfCmResourceListGetCount(ResourcesRaw)
                                    : 0;
    translatedCount = ResourcesTranslated != NULL
                          ? WdfCmResourceListGetCount(ResourcesTranslated)
                          : 0;
    Facts->ResourceCount = translatedCount;

    IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
            "gate2-resources raw=%lu translated=%lu\n", rawCount,
            translatedCount);

    for (index = 0; index < translatedCount; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR translated =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR raw =
            index < rawCount
                ? WdfCmResourceListGetDescriptor(ResourcesRaw, index)
                : NULL;

        if (translated == NULL)
            continue;

        if (translated->Type == CmResourceTypeMemory) {
            IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                    "gate2-resources [%lu] memory start=0x%llx length=0x%lx\n",
                    index,
                    (unsigned long long)translated->u.Memory.Start.QuadPart,
                    translated->u.Memory.Length);
            continue;
        }
        if (translated->Type != CmResourceTypeInterrupt) {
            IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL, "gate2-resources [%lu] %s\n",
                    index,
                    AppleBcmInterruptDiagResourceTypeName(translated->Type));
            continue;
        }

        Facts->InterruptResourceCount++;
        if (Facts->ResourceAssigned) {
            IRQ_LOG(Prefix, DPFLTR_WARNING_LEVEL,
                    "gate2-resources [%lu] a second interrupt resource was "
                    "assigned; only the first is described\n",
                    index);
            continue;
        }
        Facts->ResourceAssigned = TRUE;
        Facts->ResourceFlags = translated->Flags;
        Facts->ResourceMessageSignaled =
            (translated->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0;

        if (Facts->ResourceMessageSignaled) {
            Facts->ResourceVector = translated->u.MessageInterrupt.Translated.Vector;
            Facts->ResourceLevel = translated->u.MessageInterrupt.Translated.Level;
            /*
             * The RAW descriptor of a message-signaled interrupt carries a
             * message COUNT where the translated one carries a level. That is
             * the shape IopConnectMessageBasedInterrupt consumes -- a request
             * for N messages, not a vector -- so it is the field that proves a
             * message request was actually made.
             */
            if (raw != NULL && raw->Type == CmResourceTypeInterrupt &&
                (raw->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0) {
                Facts->ResourceMessageCount =
                    raw->u.MessageInterrupt.Raw.MessageCount;
            }
            IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                    "gate2-resources OPEN [%lu] MESSAGE-SIGNALED flags=0x%x "
                    "requested-messages=%lu vector=%lu level=%lu\n",
                    index, (unsigned)translated->Flags,
                    Facts->ResourceMessageCount, Facts->ResourceVector,
                    Facts->ResourceLevel);
        } else {
            Facts->ResourceVector = translated->u.Interrupt.Vector;
            Facts->ResourceLevel = translated->u.Interrupt.Level;
            IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL,
                    "gate2-resources CLOSED [%lu] the assigned interrupt is "
                    "LINE-BASED (flags=0x%x vector=%lu level=%lu), not "
                    "message-signaled. pci.sys never asked for a message for "
                    "this function\n",
                    index, (unsigned)translated->Flags, Facts->ResourceVector,
                    Facts->ResourceLevel);
        }
    }

    if (!Facts->ResourceAssigned) {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL, "%s",
                "gate2-resources CLOSED no interrupt resource of any kind was "
                "assigned to this device\n");
    }
}

VOID
AppleBcmInterruptDiagDescribeConnected(WDFINTERRUPT Interrupt, PCSTR Prefix,
                                       PAPPLE_BCM_INTERRUPT_FACTS Facts)
{
    WDF_INTERRUPT_INFO info;

    if (Facts == NULL)
        return;
    if (Interrupt == NULL) {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL, "%s",
                "gate3-connect CLOSED no WDFINTERRUPT object exists for this "
                "device, so nothing was ever connected\n");
        return;
    }

    WDF_INTERRUPT_INFO_INIT(&info);
    WdfInterruptGetInfo(Interrupt, &info);
    Facts->ConnectedInfoValid = TRUE;
    Facts->ConnectedMessageSignaled = info.MessageSignaled;
    Facts->ConnectedMessageNumber = info.MessageNumber;
    Facts->ConnectedVector = info.Vector;
    Facts->ConnectedIrql = info.Irql;

    if (info.MessageSignaled) {
        IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                "gate3-connect OPEN message-signaled message=%lu vector=%lu "
                "irql=%lu group=%u affinity=0x%llx\n",
                info.MessageNumber, info.Vector, (ULONG)info.Irql,
                (unsigned)info.Group,
                (unsigned long long)info.TargetProcessorSet);
    } else {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL,
                "gate3-connect CLOSED the connected interrupt is LINE-BASED "
                "(vector=%lu irql=%lu). If gate 2 reported a message-signaled "
                "resource, then IoConnectInterruptEx silently fell back: "
                "IopConnectMessageBasedInterrupt failed and KMDF's "
                "FallBackServiceRoutine was used instead. Suspects, in order: "
                "the devnode's no-message-interrupts flag "
                "(DEVICE_NODE+0x18C bit 17), a HAL MSI line bitmap with no "
                "free bit, and a HAL extension whose Type==7 line record for "
                "AIC [1672,1704) never registered\n",
                info.Vector, (ULONG)info.Irql);
    }
}

NTSTATUS
AppleBcmInterruptDiagReportMsi(APPLE_BCM_CONFIG_READ32 Read, PVOID ReadContext,
                               ULONGLONG ExpectedDoorbellIova, PCSTR Prefix,
                               PAPPLE_BCM_INTERRUPT_FACTS Facts)
{
    uint32_t config[APPLE_BCM_MSI_DIAG_CONFIG_DWORDS];
    struct apple_bcm_msi_report *report;
    ULONG index;
    NTSTATUS status;

    if (Read == NULL || Facts == NULL)
        return STATUS_INVALID_PARAMETER;

    report = &Facts->MsiReport;
    RtlZeroMemory(config, sizeof(config));
    for (index = 0; index < APPLE_BCM_MSI_DIAG_CONFIG_DWORDS; index++) {
        ULONG value = 0;

        status = Read(ReadContext, index * 4u, &value);
        if (!NT_SUCCESS(status)) {
            IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL,
                    "gate4-arming config read of offset 0x%lx failed "
                    "(0x%08lx); only %lu dword(s) were captured\n",
                    index * 4u, status, index);
            break;
        }
        config[index] = (uint32_t)value;
    }

    if (apple_bcm_msi_diag_parse(config, index, ExpectedDoorbellIova,
                                 NTASI_APPLE_BCM_MSI_AIC_LINE_BASE,
                                 report) != 0)
        return STATUS_INVALID_PARAMETER;
    Facts->MsiReportValid = TRUE;

    IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
            "gate4-arming id=%04x:%04x command=0x%04x status=0x%04x "
            "memory=%d bus-master=%d intx-disable=%d\n",
            (unsigned)report->vendor_id, (unsigned)report->device_id,
            (unsigned)report->command, (unsigned)report->status,
            report->memory_space_enabled, report->bus_master_enabled,
            report->intx_disabled);

    if (report->msi.valid) {
        IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                "gate4-arming msi-cap@0x%02x control=0x%04x enable=%d "
                "messages-capable=%u messages-enabled=%u addr64=%d "
                "per-vector-mask=%d address=0x%llx data=0x%04x\n",
                (unsigned)report->msi.offset, (unsigned)report->msi.control,
                report->msi.enabled, 1u << report->msi.multiple_capable,
                1u << report->msi.multiple_enabled, report->msi.address_64,
                report->msi.per_vector_masking,
                (unsigned long long)report->msi.address,
                (unsigned)report->msi.data);
        if (report->msi.per_vector_masking) {
            IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                    "gate4-arming msi mask=0x%08x pending=0x%08x\n",
                    (unsigned)report->msi.mask_bits,
                    (unsigned)report->msi.pending_bits);
        }
    }
    if (report->msix.valid) {
        IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                "gate4-arming msix-cap@0x%02x control=0x%04x enable=%d "
                "function-masked=%d table-size=%u\n",
                (unsigned)report->msix.offset, (unsigned)report->msix.control,
                report->msix.enabled, report->msix.function_masked,
                (unsigned)report->msix.table_size);
    }

    IRQ_LOG(Prefix,
            report->verdict == APPLE_BCM_MSI_VERDICT_ARMED
                ? DPFLTR_INFO_LEVEL
                : DPFLTR_ERROR_LEVEL,
            "gate4-arming %s verdict=%s expected-doorbell-iova=0x%llx: %s\n",
            report->verdict == APPLE_BCM_MSI_VERDICT_ARMED ? "OPEN" : "CLOSED",
            apple_bcm_msi_verdict_text(report->verdict),
            (unsigned long long)ExpectedDoorbellIova,
            apple_bcm_msi_verdict_advice(report->verdict));
    if (report->derived_aic_line_valid) {
        IRQ_LOG(Prefix, DPFLTR_INFO_LEVEL,
                "gate4-arming the HAL must have allocated AIC line %lu for "
                "this function (GsiBase %lu + MessageData %u)\n",
                (ULONG)report->derived_aic_line,
                (ULONG)NTASI_APPLE_BCM_MSI_AIC_LINE_BASE,
                (unsigned)report->msi.data);
    }
    return STATUS_SUCCESS;
}

VOID
AppleBcmInterruptDiagSummarize(const APPLE_BCM_INTERRUPT_FACTS *Facts,
                              LONG InterruptsObserved, PCSTR Prefix)
{
    BOOLEAN gate1;
    BOOLEAN gate2;
    BOOLEAN gate3;
    BOOLEAN gate4;
    BOOLEAN gate5;
    PCSTR firstClosed;
    ULONG level;

    if (Facts == NULL)
        return;

    gate1 = Facts->PolicyMsiSupportedPresent && Facts->PolicyMsiSupported != 0;
    gate2 = Facts->ResourceAssigned && Facts->ResourceMessageSignaled;
    gate3 = Facts->ConnectedInfoValid && Facts->ConnectedMessageSignaled;
    gate4 = Facts->MsiReportValid &&
            Facts->MsiReport.verdict == APPLE_BCM_MSI_VERDICT_ARMED;
    gate5 = InterruptsObserved > 0;

    if (!gate1)
        firstClosed = "1-devnode-policy";
    else if (!gate2)
        firstClosed = "2-resource-assignment";
    else if (!gate3)
        firstClosed = "3-connect";
    else if (!gate4)
        firstClosed = "4-endpoint-arming";
    else if (!gate5)
        firstClosed = "5-delivery";
    else
        firstClosed = "none";

    level = gate1 && gate2 && gate3 && gate4 && gate5 ? DPFLTR_INFO_LEVEL
                                                      : DPFLTR_ERROR_LEVEL;
    IRQ_LOG(Prefix, level,
            "MSI-GATES policy=%d resource=%d connect=%d arming=%d delivery=%d "
            "interrupts=%ld first-closed=%s\n",
            gate1, gate2, gate3, gate4, gate5, InterruptsObserved, firstClosed);

    if (gate1 && gate2 && gate3 && gate4 && !gate5) {
        IRQ_LOG(Prefix, DPFLTR_ERROR_LEVEL, "%s",
                "MSI-GATES every request-path gate is OPEN and the endpoint is "
                "armed at the DART-mapped doorbell, yet no ISR ran. The "
                "request path is therefore NOT the problem. Next measurements, "
                "in this order: (a) the APCIE port's MSI decoder enable bit, "
                "(b) the AIC MASK_SET bit for the derived line reported above, "
                "(c) whether the DART logged a fault for SID 1, and (d) the "
                "device's own interrupt mask register\n");
    }
}
