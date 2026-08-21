import pathlib
import re
import unittest


SOURCE = pathlib.Path(__file__).parents[1] / "drivers/AppleBcmBluetooth/AppleBcmBluetooth.c"
COMMON_DART = pathlib.Path(__file__).parents[1] / "drivers/AppleBcmCommon/AppleBcmDartClient.c"


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\b{re.escape(name)}\s*\([^;]*?\)\s*\{{", source, re.S)
    if match is None:
        raise ValueError(f"function not found: {name}")
    brace = match.end() - 1
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[brace:end]


class BluetoothHotRestartContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.source = SOURCE.read_text()

    def test_release_quiesces_bthx_before_ring_or_mapping_teardown(self) -> None:
        body = function_body(self.source, "AppleBcmBtEvtReleaseHardware")
        stop = body.index("AppleBcmBtStopBthxIo(context)")
        destroy = body.index("AppleBcmBtDestroyRingsOrderly(context)")
        unmap = body.index("AppleBcmBtReleaseMappedResources(context)")
        self.assertLess(stop, destroy)
        self.assertLess(stop, unmap)

    def test_release_cancels_reads_pended_outside_the_dispatch_queue(self) -> None:
        stop = function_body(self.source, "AppleBcmBtStopBthxIo")
        self.assertLess(
            stop.index("WdfIoQueueStopSynchronously(Context->BthxQueue)"),
            stop.index("WdfIoQueuePurgeSynchronously(Context->PendingEventReads)"),
        )
        self.assertIn(
            "WdfIoQueuePurgeSynchronously(Context->PendingAclReads)", stop
        )

    def test_successful_resume_reopens_bthx_only_after_transport_ready(self) -> None:
        body = function_body(self.source, "AppleBcmBtStartInterruptDependentPhase")
        ready = body.index("AppleBcmBtStageTransportReady")
        start = body.index("AppleBcmBtStartBthxIo(Context)")
        self.assertLess(ready, start)

    def test_resume_opens_pending_reads_before_dispatch(self) -> None:
        start = function_body(self.source, "AppleBcmBtStartBthxIo")
        event_reads = start.index("WdfIoQueueStart(Context->PendingEventReads)")
        acl_reads = start.index("WdfIoQueueStart(Context->PendingAclReads)")
        dispatch = start.index("WdfIoQueueStart(Context->BthxQueue)")
        self.assertLess(event_reads, dispatch)
        self.assertLess(acl_reads, dispatch)

    def test_dart_arena_is_not_released_until_dma_is_revoked(self) -> None:
        boot = function_body(self.source, "AppleBcmBtBootFirmware")
        revoke = function_body(self.source, "AppleBcmBtRevokeHostWindow")
        release = function_body(self.source, "AppleBcmBtReleaseDartResources")
        self.assertLess(
            boot.index("DartReleaseSafe = FALSE"),
            boot.index("APPLE_BCM_BT_BAR0_HOST_WINDOW_LO"),
        )
        self.assertIn("if (revoked)\n        Context->DartReleaseSafe = TRUE", revoke)
        self.assertIn("ArenaReady && !Context->DartReleaseSafe", release)

    def test_external_cold_reset_releases_quarantine_before_new_acquire(self) -> None:
        prepare = function_body(self.source, "AppleBcmBtPrepareHardwarePhysical")
        cold = prepare.index("StartPath == AppleBcmBtStartPathCold")
        safe = prepare.index("DartReleaseSafe = TRUE", cold)
        release = prepare.index("AppleBcmBtReleaseDartResources(Context)", safe)
        dart = prepare.index("AppleBcmDartClientOpen", release)
        self.assertLess(cold, safe)
        self.assertLess(safe, release)
        self.assertLess(release, dart)

    def test_new_device_object_rebinds_warm_firmware_without_flr(self) -> None:
        prepare = function_body(self.source, "AppleBcmBtPrepareHardwarePhysical")
        classify = prepare.index("StartPath == AppleBcmBtStartPathWarmRunning")
        rebind = prepare.index("WarmFirmwareRebind = TRUE", classify)
        refusal = prepare.index("AppleBcmBtPreconditionWarmStateNotRetained", rebind)
        self.assertLess(classify, rebind)
        self.assertLess(rebind, refusal)

        phase = function_body(self.source, "AppleBcmBtStartInterruptDependentPhase")
        stop = phase.index("AppleBcmBtStopWarmRti(Context)")
        arena = phase.index("AppleBcmBtSetupDartArena(Context, firmwareLength)")
        reopen = phase.index("AppleBcmBtOpenFreshHostWindow(Context)")
        setup = phase.index("AppleBcmBtSetupRti(Context)")
        self.assertLess(stop, arena)
        self.assertLess(arena, reopen)
        self.assertLess(reopen, setup)
        self.assertNotIn("InitiateFunctionLevelReset", phase)

    def test_fresh_rebind_revokes_dma_before_stopping_rti(self) -> None:
        stop = function_body(self.source, "AppleBcmBtStopWarmRti")
        size = stop.index("APPLE_BCM_BT_BAR0_HOST_WINDOW_SIZE")
        control = stop.index("APPLE_BCM_BT_BAR0_RTI_CONTROL")
        wait = stop.index("AppleBcmBtWaitBootProgress", control)
        self.assertLess(size, control)
        self.assertLess(control, wait)
        self.assertIn("APPLE_BCM_BT_BAR2_RTI_STATUS, 0", stop)
        self.assertIn("DartReleaseSafe = TRUE", stop)

    def test_parent_release_follows_child_even_on_power_failure(self) -> None:
        add = function_body(self.source, "AppleBcmBtEvtDeviceAdd")
        self.assertIn(
            "WdfReleaseHardwareOrderOnFailureAfterDescendants",
            add,
        )

    def test_failed_post_interrupt_start_releases_dart_immediately(self) -> None:
        body = function_body(
            self.source, "AppleBcmBtEvtD0EntryPostInterruptsEnabled"
        )
        failure = body.index("if (!NT_SUCCESS(status))")
        cleanup = body.index("AppleBcmBtCleanupPhysicalFailure(context)", failure)
        persist = body.index("AppleBcmBtPersistTelemetry(context)", failure)
        self.assertLess(cleanup, persist)

    def test_provider_lease_is_owned_before_local_validation(self) -> None:
        acquire = function_body(
            COMMON_DART.read_text(), "AppleBcmDartClientAcquire"
        )
        provider_ok = acquire.index("coreStatus = reply.core_status")
        owned = acquire.index("Client->Acquired = TRUE", provider_ok)
        geometry = acquire.index(
            "reply.page_shift != NTASI_DART_CLIENT_PAGE_SHIFT", owned
        )
        self.assertLess(owned, geometry)


if __name__ == "__main__":
    unittest.main()
