import pathlib
import unittest


REPO = pathlib.Path(__file__).resolve().parents[1]
GPU_INF = REPO / "drivers" / "AppleAgxGpu" / "AppleAgxGpu.inx"
MTP_INF = REPO / "drivers" / "AppleMtpHid" / "AppleMtpHid.inx"
GPU_DRIVER = REPO / "drivers" / "AppleAgxGpu" / "src" / "driver"
GPU_BUILD = REPO / "drivers" / "AppleAgxGpu" / "build-macos.sh"
GPU_PROJECT = REPO / "drivers" / "AppleAgxGpu" / "AppleAgxGpu.vcxproj"
GPU_CATALOG_CMD = (
    REPO / "integration" / "hardware" / "m2-pro" / "agx-gpu" /
    "make-apple-agx-gpu-catalog.cmd"
)
GPU_PACKAGE_BUILD = (
    REPO / "tools" / "internal" / "driver" /
    "build-apple-agx-gpu-package.sh"
)
GPU_CATALOG_QEMU = (
    REPO / "tools" / "internal" / "driver" /
    "make-apple-agx-gpu-catalog-qemu.sh"
)
GPU_RESOURCE_CORE = (
    REPO / "drivers" / "AppleAgxGpu" / "cores" / "agx-resource-core"
)


def function_body(source: str, name: str) -> str:
    start = source.index(name)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:index + 1]
    raise AssertionError(f"unterminated function {name}")


class J414sGpuDriverContractTests(unittest.TestCase):
    def test_release_diag_query_never_reads_a_terminated_process_mapping(self):
        agxkmd = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")
        uat = (GPU_DRIVER / "uat.c").read_text(encoding="utf-8")

        self.assertIn("#define AGXKMD_QUERY_MEMORY_DUMPS 0", agxkmd)
        self.assertIn("#define AGXKMD_QUERY_BO_DUMPS 0", agxkmd)
        gate = uat.index("if (!AGXKMD_QUERY_BO_DUMPS)")
        post_gate = uat.index("AgxkmdDiagReadBoUserMapping(", gate)
        self.assertLess(gate, post_gate)

    def test_release_pipe_channel_query_is_lifetime_locked_and_dump_independent(self):
        agxkmd = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")
        uat = (GPU_DRIVER / "uat.c").read_text(encoding="utf-8")
        device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")
        helper = function_body(uat, "AgxkmdDiagSamplePipeChannels")
        query = function_body(uat, "AgxkmdSubmitDiagQuery")
        d0_exit = function_body(device, "\nAgxkmdEvtDeviceD0Exit(")

        self.assertIn("#define AGXKMD_QUERY_PIPE_CHANNELS 1", agxkmd)
        self.assertIn("#define AGXKMD_QUERY_MEMORY_DUMPS 0", agxkmd)
        self.assertIn("#define AGXKMD_QUERY_BO_DUMPS 0", agxkmd)
        acquire = helper.index("WdfWaitLockAcquire(Dev->MailboxWorkLock")
        sample = helper.index("Query->pipe_chan_rptr[chan]")
        release = helper.index("WdfWaitLockRelease(Dev->MailboxWorkLock)")
        self.assertLess(acquire, sample)
        self.assertLess(sample, release)
        self.assertIn("NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED", helper)
        self.assertIn("shared->Backing.CpuAddress", helper)
        self.assertNotIn("AgxkmdDiagReadBoUserMapping", helper)
        self.assertNotIn("AgxkmdUatDiagTranslateLocked", helper)
        self.assertNotIn("RtlCopyMemory", helper)
        self.assertLess(
            query.index("AgxkmdDiagSamplePipeChannels(Dev, Query)"),
            query.index("if (AGXKMD_QUERY_MEMORY_DUMPS"),
        )
        self.assertLess(
            d0_exit.index("WdfWaitLockAcquire(devCtx->MailboxWorkLock"),
            d0_exit.index("AgxkmdFirmwareShutdown(devCtx)"),
        )
        self.assertNotIn("queueConfig.PowerManaged = WdfFalse", device)

    def test_release_queue_memory_query_is_lifetime_locked_and_bo_independent(self):
        agxkmd = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")
        uat = (GPU_DRIVER / "uat.c").read_text(encoding="utf-8")
        queue_memory = (GPU_DRIVER / "queue_memory.c").read_text(encoding="utf-8")
        helper = function_body(uat, "AgxkmdDiagSampleQueueMemory")
        query = function_body(uat, "AgxkmdSubmitDiagQuery")
        sampler = function_body(queue_memory, "AgxkmdQueueMemoryDiagSample")

        self.assertIn("#define AGXKMD_QUERY_QUEUE_MEMORY 1", agxkmd)
        self.assertIn("#define AGXKMD_QUERY_LIVE_SAMPLING 0", agxkmd)
        self.assertIn("#define AGXKMD_QUERY_BO_DUMPS 0", agxkmd)
        acquire = helper.index("WdfWaitLockAcquire(Dev->QueueLock")
        sample = helper.index("AgxkmdQueueMemoryDiagSample(")
        publish = helper.index("Query->live_buf_sampled = live.BufSampled")
        release = helper.rindex("WdfWaitLockRelease(Dev->QueueLock)")
        self.assertLess(acquire, sample)
        self.assertLess(sample, publish)
        self.assertLess(publish, release)
        self.assertIn("Query->live_buf_gpu_counter = live.BufGpuCounter", helper)
        self.assertIn("Query->live_buf_last_id = live.BufLastId", helper)
        self.assertIn("Query->live_buf_cur_id = live.BufCurId", helper)
        self.assertIn("Query->live_buf_block_count = live.BufBlockCount", helper)
        self.assertIn("Query->live_buf_ctl_total = live.BufCtlTotal", helper)
        self.assertIn("Query->live_buf_ctl_wptr = live.BufCtlWptr", helper)
        self.assertNotIn("AgxkmdDiagReadBoUserMapping", helper)
        self.assertNotIn("AgxkmdUatDiagTranslateLocked", helper)
        self.assertNotIn("RtlCopyMemory", helper)
        self.assertIn("if (!Runtime->Published)", sampler)
        self.assertNotIn("UserVa", sampler)
        self.assertNotIn("MmMapIoSpace", sampler)
        clear = query.index("Query->live_buf_sampled = 0")
        call = query.index("AgxkmdDiagSampleQueueMemory(Dev, Query)")
        self.assertLess(clear, call)
        self.assertLess(
            call,
            query.index("if (AGXKMD_QUERY_LIVE_SAMPLING)"),
        )

    def test_gpu_uses_dedicated_acpi_identity(self):
        gpu = GPU_INF.read_text(encoding="utf-8")
        mtp = MTP_INF.read_text(encoding="utf-8")

        self.assertIn("ACPI\\NTAS0023", gpu)
        self.assertNotIn("ACPI\\NTAS0050", gpu)
        self.assertIn("ACPI\\NTAS0050", mtp)

    def test_gpu_driver_remains_demand_start(self):
        gpu = GPU_INF.read_text(encoding="utf-8")

        self.assertIn("StartType      = 3", gpu)
        self.assertNotIn("StartType      = 0", gpu)
        self.assertNotIn("StartType      = 1", gpu)

    def test_gpu_catalog_uses_wdk_signtool_inside_throwaway_winpe(self):
        catalog_cmd = GPU_CATALOG_CMD.read_text(encoding="utf-8")
        package_build = GPU_PACKAGE_BUILD.read_text(encoding="utf-8")
        catalog_qemu = GPU_CATALOG_QEMU.read_text(encoding="utf-8")

        self.assertIn("signing\\signtool.exe", catalog_cmd)
        self.assertIn("/fd SHA256", catalog_cmd)
        self.assertIn("/ac", catalog_cmd)
        self.assertIn("arm64/signtool.exe", package_build)
        self.assertIn('"$stage/signing"', package_build)
        self.assertIn('"$stage/signing/signtool.exe"', catalog_qemu)
        self.assertIn("scrub_signing", catalog_qemu)
        self.assertNotIn('"$signer" sign -pkcs12', catalog_qemu)

    def test_gpu_dsd_frequency_is_required_before_identity_measurement(self):
        device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")
        acpi = (GPU_DRIVER / "acpi.c").read_text(encoding="utf-8")
        build = GPU_BUILD.read_text(encoding="utf-8")
        project = GPU_PROJECT.read_text(encoding="utf-8")

        self.assertIn("IOCTL_ACPI_EVAL_METHOD", acpi)
        self.assertIn("ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE", acpi)
        self.assertIn("ntasi_agx_dsd_parse_max_frequency", acpi)
        self.assertIn('"$driver/src/driver/acpi.c"', build)
        self.assertIn('"$driver/cores/agx-dsd-core/agx_dsd.c"', build)
        self.assertIn('src\\driver\\acpi.c', project)
        self.assertIn('cores\\agx-dsd-core\\agx_dsd.c', project)
        self.assertLess(
            device.index("AgxkmdAcpiReadMaxFrequency"),
            device.index("AgxkmdParamsMeasureIdentity"),
        )

    def test_get_time_uses_source_pinned_architectural_counter(self):
        params = (GPU_DRIVER / "ioctl_params.c").read_text(
            encoding="utf-8"
        )
        build = GPU_BUILD.read_text(encoding="utf-8")
        project = GPU_PROJECT.read_text(encoding="utf-8")

        self.assertIn("AGXKMD_ARM64_CNTPCT_EL0", params)
        self.assertIn("ARM64_CNTFRQ_EL0", params)
        self.assertIn("NTASI_AGX_T6020_COUNTER_HZ", params)
        self.assertIn("ntasi_agx_t6020_ticks_to_ns", params)
        self.assertIn("WdfRequestSetInformation(Request, sizeof(*args))",
                      params)
        self.assertNotIn("GET_TIME: read the live GPU timestamp counter",
                         params)
        self.assertIn('"$driver/cores/agx-time-core/agx_time.c"', build)
        self.assertIn('cores\\agx-time-core\\agx_time.c', project)

    def test_gpu_rtkit_platform_path_is_linked_and_fail_closed(self):
        firmware = (GPU_DRIVER / "firmware.c").read_text(encoding="utf-8")
        device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")
        params = (GPU_DRIVER / "ioctl_params.c").read_text(encoding="utf-8")
        rtkit = (GPU_DRIVER / "rtkit.c").read_text(encoding="utf-8")
        uat = (GPU_DRIVER / "uat.c").read_text(encoding="utf-8")
        build = GPU_BUILD.read_text(encoding="utf-8")
        project = GPU_PROJECT.read_text(encoding="utf-8")

        self.assertIn('"$driver/src/driver/rtkit.c"', build)
        self.assertIn('src\\driver\\rtkit.c', project)
        self.assertIn("ntasi_agx_rtkit_transport_boot", firmware)
        self.assertLess(
            firmware.index("AgxkmdRtkitPlatformStartAsc"),
            firmware.index("AgxkmdUatKernelInitialize"),
        )
        self.assertLess(
            firmware.index("AgxkmdUatKernelInitialize"),
            firmware.index("AgxkmdRtkitPlatformInitialize"),
        )
        self.assertIn("Dev->AscCpuStarted = TRUE", rtkit)
        self.assertIn("ntasi_asc_cpu_running", rtkit)
        self.assertIn("ntasi_asc_cpu_stop", rtkit)
        self.assertIn("posted START", rtkit)
        self.assertEqual(rtkit.count("ntasi_asc_init_variant"), 1)
        self.assertIn("only handle that can stop", rtkit)
        self.assertIn("Keep every partial allocation reachable", firmware)
        self.assertLess(
            firmware.index("AgxkmdRtkitPlatformShutdown", firmware.index(
                "AgxkmdFirmwareBootFail"
            )),
            firmware.index("AgxkmdHeapRuntimeShutdown", firmware.index(
                "AgxkmdFirmwareBootFail"
            )),
        )
        self.assertLess(
            firmware.index("AgxkmdHeapRuntimeShutdown", firmware.index(
                "AgxkmdFirmwareBootFail"
            )),
            firmware.index("AgxkmdInitdataRelease", firmware.index(
                "AgxkmdFirmwareBootFail"
            )),
        )
        self.assertIn('AgxkmdFirmwareBootFail(Dev, status, "ASC-start")',
                      firmware)
        self.assertIn('"context-0-UAT"', firmware)
        self.assertGreaterEqual(
            device.count("devCtx->AscCpuStarted"), 3,
        )
        self.assertIn("NTASI_AGX_EP_FIRMWARE", firmware)
        self.assertIn("NTASI_AGX_EP_DOORBELL", firmware)
        self.assertNotIn("placeholder peer_min", firmware)
        self.assertIn("MmAllocatePagesForMdlEx", rtkit)
        self.assertIn("skip.QuadPart = NTASI_AGX_UAT_PAGE_SIZE", rtkit)
        self.assertIn("MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS", rtkit)
        self.assertIn("MmNonCached", rtkit)
        self.assertIn("AgxkmdUatKernelMapPages", rtkit)
        self.assertIn("AgxkmdUatKernelInitialize", uat)
        self.assertIn("AgxkmdUatKernelShutdown", uat)
        self.assertIn("slot->ttb0, 0", uat)
        self.assertIn("AgxkmdUatTlbiAsid(0)", uat)
        self.assertIn("NTASI_AGX_UAT_TTBR1", uat)
        self.assertIn("AgxkmdUatSharedExtentsValid", uat)
        self.assertIn("sizeof(struct ntasi_agx_uat_handoff)", uat)
        self.assertIn("sizeof(struct ntasi_agx_uat_slot_ttbs)", uat)
        self.assertIn(".os = 1,       /* host-owned", uat)
        self.assertIn("AgxkmdParamsMeasureIdentity", params)
        self.assertIn("AgxkmdSgxRegister", params)
        self.assertNotIn("Dev->SgxBase + AGXKMD_SGX_", params)
        self.assertIn("AGXKMD_SGX_ID_VERSION 0xd04000u", params)
        self.assertIn("AGXKMD_SGX_CORE_MASKS_G14X 0xe01500u", params)
        self.assertIn("agxkmd_t6020_params_measured", params)
        # 0.8.24.0: GET_PARAMS publishes the measured identity whenever one
        # exists. It must NOT gate that on firmware boot -- the 0.8.23.0 build
        # did, so a device that had measured a complete T6020 topology at
        # D0Entry stage 11 still answered num_clusters_total = 0 after the
        # documented fail-open, and Mesa's agx_chip_from_params() refuses zero
        # clusters. The surviving firmware predicate is the opposite
        # direction: a live firmware peer may never see a provisional record.
        self.assertIn("agxkmd_t6020_params_publish", params)
        self.assertNotIn("if (Dev->FirmwareBooted) {", params)
        self.assertIn(
            "if (Dev->FirmwareBooted && source != "
            "AGXKMD_T6020_PARAMS_MEASURED) {",
            params,
        )
        self.assertIn("AgxkmdMappedAddress", rtkit)
        self.assertIn("NTASI_AGX_T6020_MAILBOX_OFFSET", rtkit)

        resource = (GPU_RESOURCE_CORE / "agx_resource.c").read_text(
            encoding="utf-8"
        )
        resource_header = (GPU_RESOURCE_CORE / "agx_resource.h").read_text(
            encoding="utf-8"
        )
        self.assertIn('"$driver/cores/agx-resource-core/agx_resource.c"', build)
        self.assertIn('cores\\agx-resource-core\\agx_resource.c', project)
        self.assertIn("ntasi_agx_t6020_resources_validate", device)
        self.assertIn("memoryCount != NTASI_AGX_RESOURCE_COUNT", device)
        self.assertIn("interruptCount != 1", device)
        self.assertIn("NTASI_AGX_RESOURCE_ERR_OVERLAP", resource)
        self.assertIn("NTASI_AGX_T6020_RECV_NOT_EMPTY_AIC_LINE 1146u",
                      resource_header)
        self.assertIn("AgxkmdValidateMappedResource", device)
        self.assertGreaterEqual(
            device.count("AgxkmdValidateMappedResource("), 9,
        )
        self.assertIn("MmGetPhysicalAddress", device)
        self.assertIn("PAGE_SIZE", device)
        self.assertIn("offset += PAGE_SIZE", device)
        self.assertIn("mapping provenance mismatch at +0x%llx", device)
        self.assertLess(
            device.index('status = AgxkmdValidateMappedResource(\n'
                          '        "ASC"'),
            device.index("AgxkmdTelemetryStage(devCtx, "
                          "APPLE_AGX_GPU_STAGE_APERTURES_MAPPED,\n"
                          "                         STATUS_SUCCESS)"),
        )

    def test_kernel_uat_mapping_contract_matches_current_asahi(self):
        header = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")
        rtkit = (GPU_DRIVER / "rtkit.c").read_text(encoding="utf-8")
        uat = (GPU_DRIVER / "uat.c").read_text(encoding="utf-8")
        device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")

        for protection in (
            "AgxkmdUatKernelFwPrivateRw",
            "AgxkmdUatKernelFwSharedRw",
            "AgxkmdUatKernelFwSharedRo",
            "AgxkmdUatKernelGpuSharedRw",
        ):
            self.assertIn(protection, header)
            self.assertIn(protection, uat)
        for boundary in (
            "NTASI_AGX_INITDATA_IOVA_PRIVATE_START",
            "NTASI_AGX_INITDATA_IOVA_PRIVATE_END",
            "NTASI_AGX_INITDATA_IOVA_SHARED_START",
            "NTASI_AGX_INITDATA_IOVA_SHARED_END",
            "NTASI_AGX_INITDATA_IOVA_SHARED_RO_START",
            "NTASI_AGX_INITDATA_IOVA_SHARED_RO_END",
            "NTASI_AGX_RTKIT_DVA_BASE",
            "NTASI_AGX_RTKIT_DVA_LIMIT",
            "NTASI_AGX_INITDATA_BUFFER_MGR_LOW",
            "NTASI_AGX_INITDATA_BUFFER_MGR_HIGH",
        ):
            self.assertIn(boundary, uat)
        self.assertIn("context->Root[NTASI_AGX_UAT_TTBR0]->Pa", uat)
        self.assertIn("context->Root[NTASI_AGX_UAT_TTBR1]->Pa", uat)
        self.assertIn("Dev->KernelMappingCount != 0", uat)
        self.assertIn("AGXKMD_MAX_KERNEL_MAPPINGS", header)
        self.assertIn("AGXKMD_KERNEL_ALLOCATION_RETRIES", rtkit)
        self.assertIn("AgxkmdKernelPagesAllocate(Size, FALSE, record)", rtkit)
        self.assertIn("devCtx->MapKernelTtbr1ToUser = TRUE", device)

    def test_rtkit_application_traffic_is_advertised_and_power_gated(self):
        header = (REPO / "drivers" / "AppleRtkit" /
                  "AppleRtkitRuntimeCore.h").read_text(encoding="utf-8")
        runtime = (REPO / "drivers" / "AppleRtkit" /
                   "AppleRtkitRuntimeCore.c").read_text(encoding="utf-8")
        tests = (REPO / "drivers" / "AppleRtkit" / "tests" /
                 "AppleRtkitRuntimeCoreTests.c").read_text(encoding="utf-8")

        self.assertIn("NTASI_RTKIT_ENDPOINT_BITMAP_WORDS", header)
        self.assertIn("advertised_endpoints", header)
        self.assertIn("endpoint_advertised(runtime, endpoint)", runtime)
        self.assertIn("runtime_is_running(runtime)", runtime)
        self.assertIn("((uint32_t)state & 0xffu) == NTASI_RTKIT_POWER_ON", runtime)
        self.assertIn("if (!ntasi_rtkit_ep_valid(endpoint_value))", runtime)
        self.assertIn("application_endpoints_require_advertisement_and_power",
                      tests)

    def test_channel_error_recovery_matches_asahi_owner_and_wire_contract(self):
        completion = (GPU_DRIVER / "completion.c").read_text(encoding="utf-8")
        recovery = (GPU_DRIVER / "recovery.c").read_text(encoding="utf-8")
        submit = (GPU_DRIVER / "submit.c").read_text(encoding="utf-8")
        header = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")

        self.assertIn("QueueInfoDva", header)
        self.assertIn("AgxkmdQueueMemorySubmissionResources", submit)
        self.assertIn("channel_event_slot", completion)
        self.assertIn("channelQueueInfoDva", completion)
        self.assertIn("AgxkmdCompletionTryRecoverChannel", completion)
        self.assertIn("ntasi_agx_pack_device_control_recover_channel", recovery)
        self.assertIn("NTASI_AGX_DOORBELL_DEVCTRL", recovery)
        self.assertIn("RecoverChannel command was not consumed", recovery)
        self.assertIn("ntasi_agx_queue_fail_all", completion)
        self.assertNotIn("ChannelError is NOT", completion)
        self.assertNotIn("event-slot ->", completion)

    def test_gem_mmap_offset_returns_a_fresh_windows_compatibility_token(self):
        gem = (GPU_DRIVER / "ioctl_gem.c").read_text(encoding="utf-8")
        header = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")
        device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")

        body = function_body(gem, "AgxkmdIoctlGemMmapOffset(")
        self.assertIn("NextMmapOffsetToken", header)
        self.assertIn("NextMmapOffsetToken = 0x1000u", device)
        self.assertIn("WdfWaitLockAcquire(Dev->BoLock", body)
        self.assertIn("Dev->NextMmapOffsetToken += 0x1000u", body)
        self.assertIn("args->offset = Dev->NextMmapOffsetToken", body)
        self.assertIn("WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS",
                      body)
        self.assertNotIn("TODO_GPU_IOCTL", body)

    def test_initdata_uses_bootloader_calibration_resources(self):
        device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")
        firmware = (GPU_DRIVER / "firmware.c").read_text(encoding="utf-8")
        header = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")
        resource_header = (GPU_RESOURCE_CORE / "agx_resource.h").read_text(
            encoding="utf-8"
        )

        self.assertIn("NTASI_AGX_RESOURCE_COUNT = 8", resource_header)
        for role in (
            "NTASI_AGX_RESOURCE_HWDATA_A",
            "NTASI_AGX_RESOURCE_HWDATA_B",
            "NTASI_AGX_RESOURCE_GLOBALS",
        ):
            self.assertIn(role, resource_header)
            self.assertIn(role, device)
        self.assertIn("PAGE_READONLY", device)
        self.assertIn("HwDataABase", header)
        self.assertIn("HwDataBBase", header)
        self.assertIn("HwGlobalsBase", header)
        self.assertIn(
            "ntasi_agx_initdata_g14x_v13_5_handoff_validate",
            firmware,
        )
        self.assertIn("NTASI_AGX_INITDATA_ALLOC_COUNT", firmware)
        self.assertIn("KeFlushIoBuffers", firmware)
        self.assertIn("AgxkmdInitdataRelease", firmware)
        instantiate = function_body(firmware, "AgxkmdInitdataInstantiate(")
        self.assertIn("AgxkmdInitdataRecordReady", instantiate)
        self.assertIn("AgxkmdInitdataSourceReady", instantiate)
        self.assertLess(
            instantiate.index("AgxkmdInitdataRecordReady"),
            instantiate.index(
                "ntasi_agx_initdata_g14x_v13_5_handoff_validate("
            ),
        )
        self.assertIn(
            "ntasi_agx_initdata_g14x_v13_5_channels_publish", firmware
        )
        self.assertIn("ntasi_agx_pack_device_control_initialize", firmware)
        self.assertIn("NTASI_AGX_DOORBELL_DEVCTRL", firmware)
        self.assertIn("NTASI_AGX_DOORBELL_KICKFW", firmware)
        self.assertIn("Dev->InitdataPublishedToFirmware = TRUE", firmware)
        self.assertIn(
            "AgxkmdFirmwareObserveDeviceControlInitialize", firmware)
        self.assertIn("status != STATUS_SUCCESS && status != STATUS_PENDING",
                      firmware)
        self.assertNotIn("AgxkmdWaitForDeviceControlInitialize", firmware)
        self.assertNotIn('"GFX-INIT-not-sent"', firmware)

    def test_submission_operation_matches_asahi_lifetime_and_order(self):
        submit_source = (GPU_DRIVER / "submit.c").read_text(encoding="utf-8")
        submit = function_body(submit_source, "AgxkmdSubmitEnqueue(")
        acquire = submit.index(
            "AgxkmdSubmissionCompletionOperationAcquire(Dev, completion)")
        stage = submit.index(
            "AgxkmdSubmissionPublicationStagePreDoorbellLocked(", acquire)
        publish = submit.index(
            "AgxkmdSubmissionPublicationCommitTransportLocked(", stage)
        self.assertLess(acquire, stage)
        self.assertLess(stage, publish)
        retry_budget = submit.rindex(
            "AGXKMD_ASC_RETRY_BUDGET_100NS", 0, acquire)
        self.assertLess(retry_budget, acquire)
        self.assertIn("status = STATUS_CANCELLED", submit[acquire:stage])

        memory_source = (
            GPU_DRIVER / "submission_memory.c").read_text(encoding="utf-8")
        acquire_body = function_body(
            memory_source,
            "AgxkmdSubmissionCompletionOperationAcquire(")
        release_body = function_body(
            memory_source,
            "AgxkmdSubmissionCompletionOperationRelease(")
        abort_body = function_body(
            memory_source, "AgxkmdSubmissionCompletionAbort(")
        self.assertIn(
            "ntasi_agx_initdata_g14x_v13_5_pending_submissions",
            memory_source)
        self.assertIn("ntasi_agx_operation_commit", acquire_body)
        self.assertIn("ntasi_agx_operation_release", release_body)
        self.assertIn("InterlockedCompareExchange", memory_source)
        self.assertIn("current + Delta", memory_source)
        self.assertIn("KeMemoryBarrier", memory_source)
        self.assertLess(
            abort_body.index(
                "AgxkmdSubmissionCompletionOperationRelease(Dev, Completion)"),
            abort_body.index("Completion->ShadowRing"))

        firmware = (GPU_DRIVER / "firmware.c").read_text(encoding="utf-8")
        kick_body = function_body(
            firmware, "AgxkmdFirmwareKickSubmissionOperation(")
        self.assertIn("NTASI_AGX_DOORBELL_KICKFW", kick_body)
        self.assertIn("NTASI_AGX_EP_DOORBELL", kick_body)
        self.assertIn("oneAttempt.poll_limit = 1u", kick_body)
        self.assertIn("NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT", kick_body)
        self.assertIn("return STATUS_IO_TIMEOUT", kick_body)

        operation_core = (
            REPO / "drivers" / "AppleAgxGpu" / "cores" /
            "agx-cmdstream-core" / "agx_transport_commit.c"
        ).read_text(encoding="utf-8")
        operation_commit = function_body(
            operation_core, "ntasi_agx_operation_commit(")
        self.assertLess(
            operation_commit.index("update_pending(platform->context, 1)"),
            operation_commit.index("NTASI_AGX_DOORBELL_KICKFW"))
        self.assertIn("NTASI_AGX_OPERATION_OWNED", operation_commit)
        self.assertIn("NTASI_AGX_OPERATION_KICKED", operation_commit)

    def test_async_submit_detaches_wdf_at_durable_acceptance(self):
        header = (GPU_DRIVER / "agxkmd.h").read_text(encoding="utf-8")
        device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")
        queue = (GPU_DRIVER / "ioctl_queue.c").read_text(encoding="utf-8")
        submit = function_body(queue, "AgxkmdIoctlSubmit(")
        worker = function_body(queue, "AgxkmdEvtSubmissionWorkItem(")
        complete = function_body(
            queue, "AgxkmdAsyncSubmissionCompleteHardwareLocked("
        )
        complete_wrapper = function_body(
            queue, "AgxkmdAsyncSubmissionCompleteHardware("
        )

        self.assertIn("WDFWAITLOCK AsyncWorkerLock", header)
        self.assertIn("WdfWaitLockCreate(&lockAttrs, &devCtx->AsyncWorkerLock)",
                      device)
        self.assertNotIn("WdfRequestMarkCancelableEx(", submit)
        accept = submit.index("agxkmd_async_accept_uapi(")
        detach = submit.index("context->Request = NULL")
        complete_request = submit.index(
            "WdfRequestComplete(Request, STATUS_SUCCESS)"
        )
        self.assertLess(accept, detach)
        self.assertLess(detach, complete_request)
        self.assertIn("context->RequestCompleted = TRUE", submit)
        self.assertIn("requestContext->Submission = NULL", submit)

        # The worker consumes scheduler dependencies, passes only the
        # original outputs to hardware ownership, and retains the context
        # until the exact hardware token is terminalized.
        self.assertIn("workerArgs.in_sync_count = 0", worker)
        self.assertIn(
            "&context->Syncs[context->Args.in_sync_count]", worker
        )
        enqueue = worker.index("AgxkmdSubmitEnqueue(")
        publish = worker.index("ntasi_agx_async_worker_publish(")
        self.assertLess(enqueue, publish)
        self.assertIn("context->HardwareToken = hardwareToken", worker)
        self.assertIn("context->HardwarePublished = TRUE", worker)
        self.assertIn("candidate->HardwareToken == HardwareToken", complete)
        self.assertIn("context->OutputsTerminated = TRUE", complete)
        self.assertIn("AgxkmdAsyncTerminal(context, FALSE)", complete)
        self.assertIn(
            "WdfWaitLockAcquire(Dev->AsyncWorkerLock", complete_wrapper)
        self.assertIn(
            "AgxkmdAsyncSubmissionCompleteHardwareLocked(",
            complete_wrapper)


class D0EntryFailOpenContractTests(unittest.TestCase):
    """The 0xC000009E / CM_PROB_FAILED_START contract.

    KMDF reports EVERY failed EvtDeviceD0Entry with the constant
    STATUS_DEVICE_POWER_FAILURE (0xC000009E): see
    FxPkgPnp::PnpEventHardwareAvailablePowerPolicyFailed() in
    Windows-Driver-Frameworks
    (src/framework/shared/irphandlers/pnp/pnpstatemachine.cpp), which calls
    SetPendingPnpIrpStatus(STATUS_DEVICE_POWER_FAILURE) unconditionally.  So a
    D0Entry failure is a device START failure whose real cause is erased --
    which is exactly what the 2026-07-31 boot produced.

    The expected outcome on the current boot chain is NOT a start failure.  Mu
    publishes hw_data_a/hw_data_b/globals as zero-filled placeholders and says
    so (_DSD ntasp,preboot-handoff-present = 0); the driver must reject them
    where its documented fail-open path still applies, i.e. before it starts
    the ASC CPU, builds context-0 UAT or initializes RTKit.
    """

    @staticmethod
    def _code_only(body: str) -> str:
        # Ordering is a property of the CODE.  The comments in these functions
        # name the very symbols being ordered, so strip them first.
        out = []
        index = 0
        while index < len(body):
            start = body.find("/*", index)
            if start < 0:
                out.append(body[index:])
                break
            out.append(body[index:start])
            end = body.find("*/", start + 2)
            index = len(body) if end < 0 else end + 2
        return "".join(out)

    def setUp(self):
        self.firmware = (GPU_DRIVER / "firmware.c").read_text(
            encoding="utf-8")
        self.device = (GPU_DRIVER / "device.c").read_text(encoding="utf-8")
        self.boot = self._code_only(
            function_body(self.firmware, "AgxkmdFirmwareBoot("))
        self.d0entry = function_body(self.device, "AgxkmdEvtDeviceD0Entry(")

    def test_calibration_blobs_are_rejected_before_any_hardware_starts(self):
        validate = self.boot.index(
            "ntasi_agx_initdata_g14x_v13_5_handoff_validate(")
        for later in (
            "AgxkmdRtkitPlatformStartAsc(",
            "AgxkmdUatKernelInitialize(",
            "AgxkmdRtkitPlatformInitialize(",
            "AgxkmdInitdataInstantiate(",
        ):
            self.assertLess(
                validate, self.boot.index(later),
                f"the placeholder gate must run before {later}")

    def test_the_early_gate_returns_without_the_teardown_path(self):
        # A return that reached AgxkmdFirmwareBootFail() would have started
        # hardware; the early gate must not need it.
        head = self.boot[:self.boot.index("AgxkmdRtkitPlatformStartAsc(")]
        self.assertIn("STATUS_DEVICE_CONFIGURATION_ERROR", head)
        self.assertNotIn("AgxkmdFirmwareBootFail(", head)

    def test_the_deep_gate_is_retained_as_defence_in_depth(self):
        instantiate = function_body(
            self.firmware, "AgxkmdInitdataInstantiate(")
        self.assertIn(
            "ntasi_agx_initdata_g14x_v13_5_handoff_validate(",
            instantiate)

    def test_d0entry_fail_open_still_gates_on_all_four_ownership_flags(self):
        for flag in (
            "devCtx->AscCpuStarted",
            "devCtx->RtkitInitialized",
            "devCtx->KernelUatReady",
            "devCtx->InitdataPublishedToFirmware",
        ):
            self.assertIn(flag, self.d0entry)
        self.assertIn("return STATUS_SUCCESS;", self.d0entry)

    def test_every_d0entry_failure_names_itself_before_returning(self):
        # KMDF erases the status, so each stage must log its own.
        for stage in (
            "D0Entry failed at power-up",
            "D0Entry failed at identity measurement",
            "D0Entry failing the start",
            "D0Entry failed at power commit",
        ):
            self.assertIn(stage, self.d0entry)


if __name__ == "__main__":
    unittest.main()
