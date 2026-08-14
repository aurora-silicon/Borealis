/* SPDX-License-Identifier: MIT */

/*
 * Apple SoC CPU cluster DVFS driver (t6020 / J414s).
 *
 * Binds ACPI\NTAS0031 (mu CPUF.asl), whose _CRS publishes one memory window
 * per cluster in m1n1 t6020_clusters[] order: ECPU0, PCPU0, PCPU1.  A
 * passive periodic timer samples per-CPU idle time, reduces it to a
 * per-cluster busy%, runs the portable governor (AppleCpuFreqCore.c), and
 * programs CLUSTER_PSTATE with m1n1's SET/BUSY protocol.  Firmware leaves
 * the P-clusters at their 702 MHz floor on the Windows path; this driver is
 * what lets them reach 3504 MHz.
 */

#include "AppleCpuFreq.h"

static NTSTATUS
AppleCpuFreqMapResource(
    PAPPLE_CPUFREQ_MMIO_CONTEXT Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                Descriptor->u.Memory.Length,
                                PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static VOID
AppleCpuFreqUnmapResource(
    PAPPLE_CPUFREQ_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

static ULONGLONG
AppleCpuFreqReadReg64(
    PAPPLE_CPUFREQ_MMIO_CONTEXT Mmio,
    ULONGLONG Offset
    )
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Mmio->Base + Offset));
}

static VOID
AppleCpuFreqWriteReg64(
    PAPPLE_CPUFREQ_MMIO_CONTEXT Mmio,
    ULONGLONG Offset,
    ULONGLONG Value
    )
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Mmio->Base + Offset), Value);
}

/*
 * m1n1 cpufreq_init_cluster()'s T6020 arm, re-applied because the Windows
 * boot path (m1n1 -> Mu -> Windows) never runs it -- m1n1 only initializes
 * clusters when booting Linux.  Idempotent by construction (m1n1 runs it on
 * every Linux boot over whatever state iBoot left).
 */
static VOID
AppleCpuFreqInitCluster(
    PAPPLE_CPUFREQ_CLUSTER Cluster
    )
{
    ULONGLONG apsc;

    AppleCpuFreqWriteReg64(&Cluster->Mmio, NTASI_CPUFREQ_INIT_PMGR_OFF, 1ull);
    apsc = AppleCpuFreqReadReg64(&Cluster->Mmio, NTASI_CPUFREQ_INIT_APSC_OFF);
    AppleCpuFreqWriteReg64(&Cluster->Mmio, NTASI_CPUFREQ_INIT_APSC_OFF,
                           apsc | NTASI_CPUFREQ_INIT_APSC_BIT);
}

NTSTATUS
AppleCpuFreqSetClusterPState(
    PAPPLE_CPUFREQ_CONTEXT Context,
    ULONG ClusterIndex,
    ULONG PStateIndex
    )
{
    PAPPLE_CPUFREQ_CLUSTER cluster;
    ULONGLONG reg;
    ULONGLONG encoded;
    ULONG spin;
    int rc;

    if (ClusterIndex >= Context->ClusterCount)
        return STATUS_INVALID_PARAMETER;
    cluster = &Context->Clusters[ClusterIndex];
    if (cluster->Mmio.Base == NULL || cluster->Desc == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (PStateIndex < cluster->Desc->pstate_min ||
        PStateIndex > cluster->Desc->pstate_max)
        return STATUS_INVALID_PARAMETER;

    reg = AppleCpuFreqReadReg64(&cluster->Mmio, NTASI_CPUFREQ_CLUSTER_PSTATE_OFF);
    if (!ntasi_cpufreq_pstate_needs_switch(Context->Chip->params, reg, PStateIndex)) {
        cluster->TargetPState = PStateIndex;
        return STATUS_SUCCESS;
    }

    rc = ntasi_cpufreq_pstate_encode(Context->Chip->params, reg, PStateIndex,
                                     cluster->Desc->pstate_max + 1u, &encoded);
    if (rc != NTASI_CPUFREQ_OK)
        return STATUS_INVALID_PARAMETER;

    AppleCpuFreqWriteReg64(&cluster->Mmio, NTASI_CPUFREQ_CLUSTER_PSTATE_OFF, encoded);

    /* m1n1 polls BUSY down with CLUSTER_SWITCH_TIMEOUT (400) iterations. */
    for (spin = 0; spin < NTASI_CPUFREQ_SWITCH_TIMEOUT; spin++) {
        reg = AppleCpuFreqReadReg64(&cluster->Mmio, NTASI_CPUFREQ_CLUSTER_PSTATE_OFF);
        if (!ntasi_cpufreq_pstate_busy(reg))
            break;
        KeStallExecutionProcessor(1);
    }
    if (ntasi_cpufreq_pstate_busy(reg))
        return STATUS_IO_TIMEOUT;

    cluster->TargetPState = PStateIndex;
    return STATUS_SUCCESS;
}

/*
 * Sample per-CPU idle time and reduce to per-cluster busy% (busiest member
 * CPU).  Runs at PASSIVE_LEVEL on the WDF timer.  Busy% is measured against
 * wall (interrupt) time, so a fully idle CPU reads 0 and a pegged one 100.
 */
static VOID
AppleCpuFreqSampleBusy(
    PAPPLE_CPUFREQ_CONTEXT Context,
    ULONG BusyPct[APPLE_CPUFREQ_MAX_CLUSTERS]
    )
{
    NTASI_PROCESSOR_PERF_INFO info[APPLE_CPUFREQ_MAX_CPUS];
    ULONGLONG now;
    ULONGLONG wallDelta;
    ULONG cluster;
    ULONG cpu;
    NTSTATUS status;

    for (cluster = 0; cluster < Context->ClusterCount; cluster++)
        BusyPct[cluster] = 0xFFFFFFFFu;

    if (Context->CpuCount == 0 || Context->CpuCount > APPLE_CPUFREQ_MAX_CPUS)
        return;

    status = ZwQuerySystemInformation(NTASI_SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION,
                                      info,
                                      Context->CpuCount * (ULONG)sizeof(info[0]),
                                      NULL);
    if (!NT_SUCCESS(status))
        return;

    now = KeQueryInterruptTime();
    wallDelta = now - Context->PrevInterruptTime;

    if (Context->SampleValid && wallDelta != 0) {
        for (cluster = 0; cluster < Context->ClusterCount; cluster++) {
            const struct ntasi_cpufreq_cluster_desc *desc =
                Context->Clusters[cluster].Desc;
            ULONG worst = 0;

            if (desc == NULL)
                continue;
            for (cpu = desc->cpu_first;
                 cpu < desc->cpu_first + desc->cpu_count &&
                 cpu < Context->CpuCount;
                 cpu++) {
                ULONGLONG idleDelta =
                    (ULONGLONG)(info[cpu].IdleTime.QuadPart -
                                Context->PrevIdleTime[cpu].QuadPart);
                ULONG busy;

                if (idleDelta >= wallDelta) {
                    busy = 0;
                } else {
                    busy = (ULONG)(((wallDelta - idleDelta) * 100ull) / wallDelta);
                }
                if (busy > worst)
                    worst = busy;
            }
            BusyPct[cluster] = worst;
        }
    }

    for (cpu = 0; cpu < Context->CpuCount; cpu++)
        Context->PrevIdleTime[cpu] = info[cpu].IdleTime;
    Context->PrevInterruptTime = now;
    Context->SampleValid = TRUE;
}

VOID
AppleCpuFreqEvtSampleTimer(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = WdfTimerGetParentObject(Timer);
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(device);
    ULONG busyPct[APPLE_CPUFREQ_MAX_CLUSTERS];
    ULONG index;
    BOOLEAN rearm;

    WdfWaitLockAcquire(context->Lock, NULL);

    AppleCpuFreqSampleBusy(context, busyPct);

    for (index = 0; index < context->ClusterCount; index++) {
        PAPPLE_CPUFREQ_CLUSTER cluster = &context->Clusters[index];
        ULONGLONG reg;
        ULONG current;
        ULONG target;
        ULONG busy;

        if (cluster->Mmio.Base == NULL || cluster->Desc == NULL)
            continue;

        busy = busyPct[index];
        cluster->LastBusyPct = busy;

        reg = AppleCpuFreqReadReg64(&cluster->Mmio,
                                    NTASI_CPUFREQ_CLUSTER_PSTATE_OFF);
        current = ntasi_cpufreq_pstate_decode(context->Chip->params, reg);

        if (busy == 0xFFFFFFFFu) {
            /* First tick after (re)start: no utilization window yet. */
            continue;
        }

        target = ntasi_cpufreq_governor_target(cluster->Desc,
                                               &cluster->GovConfig,
                                               &cluster->GovState,
                                               current, busy);
        if (target != current)
            (VOID)AppleCpuFreqSetClusterPState(context, index, target);
    }

    rearm = context->SamplerRunning;
    WdfWaitLockRelease(context->Lock);

    if (rearm)
        WdfTimerStart(context->SampleTimer,
                      WDF_REL_TIMEOUT_IN_MS(context->SampleIntervalMs));
}

static ULONG
AppleCpuFreqReadParamULong(
    WDFKEY Key,
    PCUNICODE_STRING Name,
    ULONG DefaultValue
    )
{
    ULONG value = DefaultValue;

    if (Key != NULL)
        (VOID)WdfRegistryQueryULong(Key, Name, &value);
    return value;
}

static VOID
AppleCpuFreqLoadConfig(
    PAPPLE_CPUFREQ_CONTEXT Context
    )
{
    WDFKEY key = NULL;
    ULONG governor;
    ULONG index;
    DECLARE_CONST_UNICODE_STRING(governorName, APPLE_CPUFREQ_PARAM_GOVERNOR);
    DECLARE_CONST_UNICODE_STRING(sampleName, APPLE_CPUFREQ_PARAM_SAMPLE_MS);
    DECLARE_CONST_UNICODE_STRING(headroomName, APPLE_CPUFREQ_PARAM_HEADROOM_PCT);
    DECLARE_CONST_UNICODE_STRING(saturationName, APPLE_CPUFREQ_PARAM_SATURATION_PCT);
    DECLARE_CONST_UNICODE_STRING(hysteresisName, APPLE_CPUFREQ_PARAM_DOWN_HYSTERESIS);
    DECLARE_CONST_UNICODE_STRING(clusterInitName, APPLE_CPUFREQ_PARAM_CLUSTER_INIT);

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                                       WDF_NO_OBJECT_ATTRIBUTES,
                                                       &key)))
        key = NULL;

    governor = AppleCpuFreqReadParamULong(key, &governorName,
                                          NTASI_CPUFREQ_GOV_ONDEMAND);
    if (governor > NTASI_CPUFREQ_GOV_USERSPACE)
        governor = NTASI_CPUFREQ_GOV_ONDEMAND;
    Context->Governor = (enum ntasi_cpufreq_governor)governor;

    Context->SampleIntervalMs =
        AppleCpuFreqReadParamULong(key, &sampleName, APPLE_CPUFREQ_DEFAULT_SAMPLE_MS);
    if (Context->SampleIntervalMs < APPLE_CPUFREQ_MIN_SAMPLE_MS)
        Context->SampleIntervalMs = APPLE_CPUFREQ_MIN_SAMPLE_MS;
    if (Context->SampleIntervalMs > APPLE_CPUFREQ_MAX_SAMPLE_MS)
        Context->SampleIntervalMs = APPLE_CPUFREQ_MAX_SAMPLE_MS;

    Context->HeadroomPct = AppleCpuFreqReadParamULong(
        key, &headroomName, APPLE_CPUFREQ_DEFAULT_HEADROOM_PCT);
    if (Context->HeadroomPct < 100u || Context->HeadroomPct > 400u)
        Context->HeadroomPct = APPLE_CPUFREQ_DEFAULT_HEADROOM_PCT;

    Context->SaturationPct = AppleCpuFreqReadParamULong(
        key, &saturationName, APPLE_CPUFREQ_DEFAULT_SATURATION_PCT);
    if (Context->SaturationPct < 50u || Context->SaturationPct > 100u)
        Context->SaturationPct = APPLE_CPUFREQ_DEFAULT_SATURATION_PCT;

    Context->DownHysteresis = AppleCpuFreqReadParamULong(
        key, &hysteresisName, APPLE_CPUFREQ_DEFAULT_DOWN_HYSTERESIS);
    if (Context->DownHysteresis < 1u || Context->DownHysteresis > 32u)
        Context->DownHysteresis = APPLE_CPUFREQ_DEFAULT_DOWN_HYSTERESIS;

    Context->ClusterInit = AppleCpuFreqReadParamULong(key, &clusterInitName, 1u);

    for (index = 0; index < Context->ClusterCount; index++) {
        PAPPLE_CPUFREQ_CLUSTER cluster = &Context->Clusters[index];
        UNICODE_STRING minString;
        UNICODE_STRING maxString;
        ULONG value;

        if (cluster->Desc == NULL)
            continue;

        RtlZeroMemory(&cluster->GovState, sizeof(cluster->GovState));
        cluster->GovConfig.governor = Context->Governor;
        cluster->GovConfig.headroom_pct = Context->HeadroomPct;
        cluster->GovConfig.saturation_pct = Context->SaturationPct;
        cluster->GovConfig.down_hysteresis = Context->DownHysteresis;
        cluster->GovConfig.pstate_min = cluster->Desc->pstate_min;
        cluster->GovConfig.pstate_max = cluster->Desc->pstate_max;

        if (key != NULL) {
            static const PCWSTR minNames[APPLE_CPUFREQ_MAX_CLUSTERS] = {
                L"Cluster0MinPState", L"Cluster1MinPState",
                L"Cluster2MinPState", L"Cluster3MinPState",
                L"Cluster4MinPState", L"Cluster5MinPState",
                L"Cluster6MinPState", L"Cluster7MinPState",
            };
            static const PCWSTR maxNames[APPLE_CPUFREQ_MAX_CLUSTERS] = {
                L"Cluster0MaxPState", L"Cluster1MaxPState",
                L"Cluster2MaxPState", L"Cluster3MaxPState",
                L"Cluster4MaxPState", L"Cluster5MaxPState",
                L"Cluster6MaxPState", L"Cluster7MaxPState",
            };

            RtlInitUnicodeString(&minString, minNames[index]);
            RtlInitUnicodeString(&maxString, maxNames[index]);

            value = AppleCpuFreqReadParamULong(key, &minString,
                                               cluster->Desc->pstate_min);
            if (value >= cluster->Desc->pstate_min &&
                value <= cluster->Desc->pstate_max)
                cluster->GovConfig.pstate_min = value;

            value = AppleCpuFreqReadParamULong(key, &maxString,
                                               cluster->Desc->pstate_max);
            if (value >= cluster->GovConfig.pstate_min &&
                value <= cluster->Desc->pstate_max)
                cluster->GovConfig.pstate_max = value;
        }
    }

    if (key != NULL)
        WdfRegistryClose(key);
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleCpuFreqEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleCpuFreqEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_TIMER_CONFIG timerConfig;
    PAPPLE_CPUFREQ_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleCpuFreqEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleCpuFreqEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleCpuFreqEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleCpuFreqEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_CPUFREQ_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleCpuFreqGetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    context->Chip = &ntasi_cpufreq_chip_t6020;

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &context->Lock);
    if (!NT_SUCCESS(status))
        return status;

    /* One-shot, re-armed from the callback: KMDF rejects PERIODIC timers
     * combined with WdfExecutionLevelPassive (WdfTimerCreate fails, which
     * fails AddDevice -- measured on hardware as CM_PROB_FAILED_ADD). */
    WDF_TIMER_CONFIG_INIT(&timerConfig, AppleCpuFreqEvtSampleTimer);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &attributes, &context->SampleTimer);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device,
                                            &GUID_DEVINTERFACE_APPLE_CPUFREQ,
                                            NULL);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = AppleCpuFreqEvtIoDeviceControl;
    return WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                            WDF_NO_HANDLE);
}

NTSTATUS
AppleCpuFreqEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    ULONG memoryIndex = 0;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    context->ClusterCount = 0;

    /*
     * The NTAS0031 _CRS publishes one memory window per cluster, in
     * chip-desc order (ECPU0, PCPU0, PCPU1 for t6020) -- see CPUF.asl.
     * Refuse interrupts/connections outright (this device has none) and
     * refuse a window-count mismatch rather than guessing which cluster a
     * window belongs to.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt ||
            descriptor->Type == CmResourceTypeConnection) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;

        if (memoryIndex >= context->Chip->cluster_count ||
            memoryIndex >= APPLE_CPUFREQ_MAX_CLUSTERS) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }

        status = AppleCpuFreqMapResource(&context->Clusters[memoryIndex].Mmio,
                                         descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
        context->Clusters[memoryIndex].Desc =
            &context->Chip->clusters[memoryIndex];
        context->Clusters[memoryIndex].LastBusyPct = 0xFFFFFFFFu;
        memoryIndex++;
    }

    if (memoryIndex != context->Chip->cluster_count) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    context->ClusterCount = memoryIndex;

Exit:
    if (!NT_SUCCESS(status)) {
        for (index = 0; index < APPLE_CPUFREQ_MAX_CLUSTERS; index++)
            AppleCpuFreqUnmapResource(&context->Clusters[index].Mmio);
        context->ClusterCount = 0;
    }
    return status;
}

NTSTATUS
AppleCpuFreqEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(Device);
    ULONG index;

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    for (index = 0; index < APPLE_CPUFREQ_MAX_CLUSTERS; index++)
        AppleCpuFreqUnmapResource(&context->Clusters[index].Mmio);
    context->ClusterCount = 0;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleCpuFreqEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(Device);
    ULONG index;

    UNREFERENCED_PARAMETER(PreviousState);

    context->CpuCount = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    if (context->CpuCount > APPLE_CPUFREQ_MAX_CPUS)
        context->CpuCount = APPLE_CPUFREQ_MAX_CPUS;
    context->SampleValid = FALSE;

    AppleCpuFreqLoadConfig(context);

    for (index = 0; index < context->ClusterCount; index++) {
        PAPPLE_CPUFREQ_CLUSTER cluster = &context->Clusters[index];

        if (context->ClusterInit != 0)
            AppleCpuFreqInitCluster(cluster);

        /* Give performance/powersave their steady state immediately; the
         * ondemand governor starts adjusting from whatever firmware left
         * once the first utilization window completes. */
        if (context->Governor == NTASI_CPUFREQ_GOV_PERFORMANCE)
            (VOID)AppleCpuFreqSetClusterPState(
                context, index, cluster->GovConfig.pstate_max);
        else if (context->Governor == NTASI_CPUFREQ_GOV_POWERSAVE)
            (VOID)AppleCpuFreqSetClusterPState(
                context, index, cluster->GovConfig.pstate_min);
    }

    context->SamplerRunning = TRUE;
    WdfTimerStart(context->SampleTimer,
                  WDF_REL_TIMEOUT_IN_MS(context->SampleIntervalMs));
    return STATUS_SUCCESS;
}

NTSTATUS
AppleCpuFreqEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    /* Clear the re-arm flag under the lock, then stop-and-wait: any tick in
     * flight finishes without re-arming, so no callback can touch MMIO after
     * this returns; clusters keep their last programmed p-state, which is
     * safe (hardware clock-gates idle cores regardless). */
    WdfWaitLockAcquire(context->Lock, NULL);
    context->SamplerRunning = FALSE;
    WdfWaitLockRelease(context->Lock);
    WdfTimerStop(context->SampleTimer, TRUE);
    return STATUS_SUCCESS;
}

VOID
AppleCpuFreqEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t information = 0;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    WdfWaitLockAcquire(context->Lock, NULL);

    switch (IoControlCode) {
    case IOCTL_APPLE_CPUFREQ_QUERY_STATUS: {
        PAPPLE_CPUFREQ_STATUS out;
        ULONG index;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        RtlZeroMemory(out, sizeof(*out));
        out->Governor = (UINT32)context->Governor;
        out->SampleIntervalMs = context->SampleIntervalMs;
        out->ClusterCount = context->ClusterCount;
        for (index = 0; index < context->ClusterCount; index++) {
            PAPPLE_CPUFREQ_CLUSTER cluster = &context->Clusters[index];
            PAPPLE_CPUFREQ_CLUSTER_STATUS cs = &out->Clusters[index];
            ULONGLONG reg;
            ULONG nameIndex;

            if (cluster->Desc == NULL || cluster->Mmio.Base == NULL)
                continue;
            for (nameIndex = 0;
                 nameIndex < sizeof(cs->Name) - 1 &&
                 cluster->Desc->name[nameIndex] != '\0';
                 nameIndex++)
                cs->Name[nameIndex] = cluster->Desc->name[nameIndex];

            reg = AppleCpuFreqReadReg64(&cluster->Mmio, NTASI_CPUFREQ_STATUS_OFF);
            cs->CurrentPState = ntasi_cpufreq_status_cur_pstate(reg);
            reg = AppleCpuFreqReadReg64(&cluster->Mmio, NTASI_CPUFREQ_PLL_FACTOR_OFF);
            cs->PllKhz = ntasi_cpufreq_pll_khz(reg);
            cs->TargetPState = cluster->TargetPState;
            cs->BusyPct = cluster->LastBusyPct;
            cs->MinPState = cluster->GovConfig.pstate_min;
            cs->MaxPState = cluster->GovConfig.pstate_max;
            cs->OppCount = cluster->Desc->opp_count;
        }
        information = sizeof(*out);
        break;
    }
    case IOCTL_APPLE_CPUFREQ_SET_GOVERNOR: {
        PAPPLE_CPUFREQ_SET_GOVERNOR_IN in;
        ULONG index;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (in->Governor > APPLE_CPUFREQ_GOVERNOR_USERSPACE) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        context->Governor = (enum ntasi_cpufreq_governor)in->Governor;
        for (index = 0; index < context->ClusterCount; index++) {
            PAPPLE_CPUFREQ_CLUSTER cluster = &context->Clusters[index];

            cluster->GovConfig.governor = context->Governor;
            RtlZeroMemory(&cluster->GovState, sizeof(cluster->GovState));
            if (context->Governor == NTASI_CPUFREQ_GOV_PERFORMANCE)
                (VOID)AppleCpuFreqSetClusterPState(
                    context, index, cluster->GovConfig.pstate_max);
            else if (context->Governor == NTASI_CPUFREQ_GOV_POWERSAVE)
                (VOID)AppleCpuFreqSetClusterPState(
                    context, index, cluster->GovConfig.pstate_min);
        }
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_APPLE_CPUFREQ_SET_PSTATE: {
        PAPPLE_CPUFREQ_SET_PSTATE_IN in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (context->Governor != NTASI_CPUFREQ_GOV_USERSPACE) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        status = AppleCpuFreqSetClusterPState(context, in->ClusterIndex,
                                              in->PState);
        break;
    }
    case IOCTL_APPLE_CPUFREQ_QUERY_TABLE: {
        PAPPLE_CPUFREQ_QUERY_TABLE_IN in;
        PAPPLE_CPUFREQ_TABLE out;
        const struct ntasi_cpufreq_cluster_desc *desc;
        ULONG index;
        ULONG clusterIndex;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        clusterIndex = in->ClusterIndex;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (clusterIndex >= context->ClusterCount) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        desc = context->Clusters[clusterIndex].Desc;
        RtlZeroMemory(out, sizeof(*out));
        out->ClusterIndex = clusterIndex;
        out->OppCount = desc->opp_count;
        for (index = 0; index < desc->opp_count &&
                        index < APPLE_CPUFREQ_MAX_OPPS; index++) {
            out->Opps[index].PState = desc->opps[index].pstate;
            out->Opps[index].Mhz = desc->opps[index].mhz;
        }
        information = sizeof(*out);
        break;
    }
    default:
        break;
    }

    WdfWaitLockRelease(context->Lock);
    WdfRequestCompleteWithInformation(Request, status, information);
}
