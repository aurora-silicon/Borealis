from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
GPU = ROOT / "drivers" / "AppleAgxGpu"


class J414sGpuFileCleanupContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.header = (GPU / "src/driver/agxkmd.h").read_text()
        cls.device = (GPU / "src/driver/device.c").read_text()
        cls.queue = (GPU / "src/driver/ioctl_queue.c").read_text()
        cls.sync = (GPU / "src/driver/ioctl_sync.c").read_text()
        cls.completion = (GPU / "src/driver/completion.c").read_text()
        cls.gem = (GPU / "src/driver/ioctl_gem.c").read_text()
        cls.async_test = (
            GPU
            / "cores/agx-async-sync-core/test_agx_async_sync.c"
        ).read_text()

    def test_file_close_captures_device_owned_identity_and_never_tears_down(self):
        record_start = self.device.index(
            "typedef struct _AGXKMD_DEFERRED_FILE_CLEANUP")
        record_end = self.device.index(
            "} AGXKMD_DEFERRED_FILE_CLEANUP", record_start)
        record = self.device[record_start:record_end]
        self.assertIn("uint64_t TimestampOwnerId", record)
        self.assertIn("uint32_t VmIds[AGXKMD_MAX_VMS]", record)
        self.assertIn("uint32_t BoHandles[AGXKMD_MAX_BOS]", record)
        self.assertIn("uint32_t QueueIds[AGXKMD_MAX_QUEUES]", record)
        self.assertNotIn("PAGXKMD_FILE_CONTEXT", record)
        self.assertNotIn("WDFFILEOBJECT", record)

        close_start = self.device.index("AgxkmdEvtFileClose(")
        close = self.device[close_start:]
        sync_cleanup = close.index("WdfSpinLockAcquire(devCtx->SyncLock)")
        lifetime_cleanup = close[:sync_cleanup]
        self.assertIn("AgxkmdDeferredFileCleanupCapture(", lifetime_cleanup)
        self.assertNotIn("AgxkmdQueueHwDestroy(", lifetime_cleanup)
        self.assertNotIn("AgxkmdReleaseOwnedBindings(", lifetime_cleanup)
        self.assertNotIn("AgxkmdBoRelease", lifetime_cleanup)
        self.assertNotIn("AgxkmdUatContextDestroy(", lifetime_cleanup)

    def test_capture_is_bounded_and_oom_is_non_destructive(self):
        capture_start = self.device.index("AgxkmdDeferredFileCleanupCapture(")
        capture_end = self.device.index("\nNTSTATUS\nAgxkmdCreateDevice(",
                                        capture_start)
        capture = self.device[capture_start:capture_end]
        self.assertIn("OwnedVmCount > AGXKMD_MAX_VMS", capture)
        self.assertIn("OwnedBoCount > AGXKMD_MAX_BOS", capture)
        self.assertIn("OwnedQueueCount > AGXKMD_MAX_QUEUES", capture)
        self.assertIn("POOL_FLAG_NON_PAGED", capture)

        close_start = self.device.index("AgxkmdEvtFileClose(")
        close = self.device[close_start:]
        oom_start = close.index("if (!NT_SUCCESS(cleanupCaptureStatus))")
        oom_end = close.index("WdfSpinLockAcquire(devCtx->SyncLock)", oom_start)
        oom = close[oom_start:oom_end]
        self.assertIn("DiagDeferredFileCleanupCaptureFailures", oom)
        self.assertNotIn("AgxkmdQueueHwDestroy", oom)
        self.assertNotIn("AgxkmdReleaseOwnedBindings", oom)
        self.assertNotIn("AgxkmdBoRelease", oom)
        self.assertNotIn("AgxkmdUatContextDestroy", oom)

    def test_worker_enforces_queue_and_owner_gate_before_memory_teardown(self):
        try_start = self.device.index("AgxkmdDeferredFileCleanupTry(")
        try_end = self.device.index("\nVOID\nAgxkmdDeferredFileCleanupKick(",
                                    try_start)
        body = self.device[try_start:try_end]
        close_owner = body.index("AgxkmdAsyncSubmissionCloseOwner(")
        queue_destroy = body.index("AgxkmdQueueHwDestroy(")
        owner_pending = body.index("AgxkmdAsyncSubmissionOwnerPending(")
        hard_return = body.index("if (pending)\n        return FALSE;",
                                 owner_pending)
        timestamp = body.index("AgxkmdTimestampOwnerCleanup(", hard_return)
        bindings = body.index("AgxkmdReleaseOwnedBindings(", timestamp)
        bo = body.index("AgxkmdBoReleaseAndClose(", bindings)
        vm = body.index("AgxkmdUatContextDestroy(", bo)
        self.assertLess(close_owner, queue_destroy)
        self.assertLess(queue_destroy, owner_pending)
        self.assertLess(owner_pending, hard_return)
        self.assertLess(hard_return, timestamp)
        self.assertLess(timestamp, bindings)
        self.assertLess(bindings, bo)
        self.assertLess(bo, vm)

    def test_list_spinlock_is_not_held_across_cleanup_calls(self):
        worker_start = self.device.index(
            "AgxkmdEvtDeferredFileCleanupWorkItem(")
        worker_end = self.device.index(
            "\nstatic NTSTATUS\nAgxkmdDeferredFileCleanupCapture(",
            worker_start)
        worker = self.device[worker_start:worker_end]
        remove = worker.index("RemoveHeadList(")
        release = worker.index(
            "WdfSpinLockRelease(dev->DeferredFileCleanupLock)", remove)
        attempt = worker.index("AgxkmdDeferredFileCleanupTry(", release)
        reacquire = worker.index(
            "WdfSpinLockAcquire(dev->DeferredFileCleanupLock)", attempt)
        self.assertLess(remove, release)
        self.assertLess(release, attempt)
        self.assertLess(attempt, reacquire)
        self.assertIn("passCount = dev->DeferredFileCleanupCount", worker)

    def test_async_close_cancels_reversible_and_retains_published(self):
        start = self.queue.index("AgxkmdAsyncSubmissionCloseOwner(")
        end = self.queue.index(
            "\nNTSTATUS\nAgxkmdAsyncSubmissionCompleteHardwareLocked(",
            start)
        body = self.queue[start:end]
        acquire = body.index("WdfWaitLockAcquire(Dev->AsyncWorkerLock")
        published = body.index("candidate->HardwarePublished")
        cancel = body.index("ntasi_agx_async_cancel(", published)
        terminal = body.index("AgxkmdAsyncTerminal(context, FALSE)", cancel)
        release = body.index("WdfWaitLockRelease(Dev->AsyncWorkerLock)",
                             terminal)
        self.assertLess(acquire, published)
        self.assertLess(published, cancel)
        self.assertLess(cancel, terminal)
        self.assertLess(terminal, release)
        self.assertIn("AgxkmdAsyncSubmissionOwnerPending(Dev, OwnerId)", body)

    def test_terminal_and_completion_release_both_kick_retry(self):
        complete_start = self.queue.index("AgxkmdAsyncComplete(")
        complete_end = self.queue.index("\nstatic VOID\nAgxkmdAsyncDetachRequest(",
                                        complete_start)
        complete = self.queue[complete_start:complete_end]
        unregister = complete.index("dev->AsyncContexts[Context->RegistrySlot] = NULL")
        free = complete.index("ExFreePoolWithTag(Context", unregister)
        kick = complete.index("AgxkmdDeferredFileCleanupKick(dev)", free)
        self.assertLess(unregister, free)
        self.assertLess(free, kick)

        retirement_start = self.completion.index(
            "AgxkmdEvtCompletionWorkItem(")
        retirement = self.completion[retirement_start:]
        release = retirement.index("AgxkmdSubmissionCompletionRelease(")
        retry = retirement.index("AgxkmdDeferredFileCleanupKick(devCtx)",
                                 release)
        self.assertLess(release, retry)

    def test_power_callbacks_flush_and_refuse_pending_cleanup(self):
        release_start = self.device.index("AgxkmdEvtDeviceReleaseHardware(")
        release_end = self.device.index("\nNTSTATUS\nAgxkmdEvtDeviceD0Entry(",
                                        release_start)
        release = self.device[release_start:release_end]
        d0_start = self.device.index("AgxkmdEvtDeviceD0Exit(")
        d0_end = self.device.index("\nVOID\nAgxkmdEvtFileCreate(", d0_start)
        d0 = self.device[d0_start:d0_end]
        for body in (release, d0):
            flush = body.index(
                "WdfWorkItemFlush(devCtx->DeferredFileCleanupWorkItem)")
            pending = body.index("AgxkmdDeferredFileCleanupPending(devCtx)",
                                 flush)
            shutdown = body.index("AgxkmdQueuePersistentShutdown(devCtx)",
                                  pending)
            self.assertLess(flush, pending)
            self.assertLess(pending, shutdown)

    def test_sync_and_bo_partial_cleanup_are_idempotent(self):
        self.assertIn("AgxkmdAsyncReapDeferredSyncDestroys(", self.queue)
        self.assertIn("AgxkmdReapDeferredSyncDestroys(Dev);", self.queue)
        reaper_start = self.sync.index("AgxkmdReapDeferredSyncDestroys(")
        reaper_end = self.sync.index("\nNTSTATUS\nAgxkmdIoctlSyncobjCreate(",
                                     reaper_start)
        reaper = self.sync[reaper_start:reaper_end]
        sync_lock = reaper.index("WdfSpinLockAcquire(Dev->SyncLock)")
        async_lock = reaper.index("WdfSpinLockAcquire(Dev->AsyncLock)")
        self.assertLess(sync_lock, async_lock)
        self.assertIn("NTASI_KMD_SYNCOBJ_ERR_NOT_FOUND", reaper)

        bo_start = self.gem.index("AgxkmdBoReleaseAndClose(")
        bo_end = self.gem.index("\nNTSTATUS\nAgxkmdBoFinalizeDeferredClose(",
                                bo_start)
        bo = self.gem[bo_start:bo_end]
        self.assertIn("status == STATUS_NOT_FOUND", bo)
        self.assertIn("AgxkmdObjBoClose(Dev, Handle)", bo)

    def test_portable_contract_covers_waiting_ready_and_published(self):
        start = self.async_test.index(
            "test_file_close_retirement_gates_async_lifetime(")
        body = self.async_test[start:self.async_test.index("\nint main", start)]
        self.assertIn("WAITING close stays busy", body)
        self.assertIn("READY close stays busy", body)
        self.assertIn("PUBLISHED close cannot revoke", body)
        self.assertIn("PUBLISHED queue becomes destroyable", body)
        self.assertIn("ntasi_agx_async_cancel(", body)
        self.assertIn("ntasi_agx_async_finish(", body)


if __name__ == "__main__":
    unittest.main()
