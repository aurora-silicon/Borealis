from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
GPU = ROOT / "drivers" / "AppleAgxGpu"


class J414sGpuSyncWaitContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.header = (GPU / "src/driver/agxkmd.h").read_text()
        cls.device = (GPU / "src/driver/device.c").read_text()
        cls.ioctl = (GPU / "src/driver/ioctl.c").read_text()
        cls.sync = (GPU / "src/driver/ioctl_sync.c").read_text()
        cls.wait = (GPU / "src/driver/sync_wait.c").read_text()
        cls.completion = (GPU / "src/driver/completion.c").read_text()
        cls.submit = (GPU / "src/driver/ioctl_queue.c").read_text()
        cls.project = (GPU / "AppleAgxGpu.vcxproj").read_text()
        cls.cross_build = (GPU / "build-macos.sh").read_text()

    def test_pending_wait_is_registered_and_cancelable_under_sync_lock(self):
        self.assertIn("ntasi_kmd_syncobj_wait_begin", self.sync)
        self.assertIn("AgxkmdSyncWaitPendLocked", self.sync)
        self.assertIn("WdfRequestMarkCancelableEx", self.wait)
        self.assertIn("AgxkmdEvtSyncWaitCancel", self.wait)
        self.assertNotIn("TODO_GPU_IOCTL(\"SYNCOBJ_WAIT", self.sync)

    def test_honeykrisp_wait_for_submit_and_infinite_timeout_are_preserved(self):
        self.assertIn("NTASI_KMD_SYNCOBJ_WAIT_FOR_SUBMIT", self.sync)
        self.assertIn("timeoutNanoseconds == INT64_MAX", self.sync)
        self.assertIn("timeoutNanoseconds <= 0 ? 0", self.sync)
        self.assertIn("DeadlineNanoseconds != UINT64_MAX", self.wait)
        self.assertIn("KeQueryPerformanceCounter", self.wait)
        self.assertIn("Mesa's Windows CLOCK_MONOTONIC", self.wait)
        self.assertIn("ntasi_agx_sync_wait_qpc_to_ns", self.wait)

    def test_expired_wait_is_a_failing_ioctl_status(self):
        self.assertIn("completion.Status = STATUS_IO_TIMEOUT", self.wait)
        self.assertNotIn("completion.Status = STATUS_TIMEOUT", self.wait)

    def test_all_sync_mutation_boundaries_service_waiters(self):
        self.assertGreaterEqual(self.sync.count("AgxkmdSyncWaitService(Dev)"), 4)
        self.assertIn("AgxkmdSyncWaitService(Dev);", self.submit)
        unlock = self.completion.index("WdfSpinLockRelease(Dev->SyncLock)")
        service = self.completion.index("AgxkmdSyncWaitService(Dev)", unlock)
        self.assertLess(unlock, service)

    def test_timer_and_power_stop_have_explicit_ownership(self):
        self.assertIn("WdfTimerCreate", self.device)
        self.assertIn("ntasi_agx_sync_wait_registry_init", self.device)
        self.assertIn("AGXKMD_REQUEST_KIND_SYNC_WAIT", self.ioctl)
        self.assertIn("AgxkmdSyncWaitStop", self.ioctl)
        self.assertIn("WdfRequestStopAcknowledge(Request, TRUE)", self.wait)
        clear = self.wait.index("AgxkmdSyncWaitClearRequest(Request);", self.wait.index("AgxkmdSyncWaitStop("))
        requeue = self.wait.index("WdfRequestStopAcknowledge(Request, TRUE)", clear)
        self.assertLess(clear, requeue)
        resume = self.ioctl.index("AgxkmdEvtIoResume(")
        self.assertIn("AGXKMD_REQUEST_KIND_SYNC_WAIT", self.ioctl[resume:])

    def test_cancel_unmark_never_runs_while_sync_lock_is_held(self):
        for marker in ("WdfRequestUnmarkCancelable(\n", "WdfRequestUnmarkCancelable(Request)"):
            start = 0
            while True:
                found = self.wait.find(marker, start)
                if found < 0:
                    break
                acquire = self.wait.rfind("WdfSpinLockAcquire", 0, found)
                release = self.wait.rfind("WdfSpinLockRelease", 0, found)
                self.assertGreater(release, acquire)
                start = found + len(marker)

    def test_available_and_deadline_flags_follow_linux_roles(self):
        self.assertIn("non-timeline drm_syncobj_wait ioctl rejects AVAILABLE", self.sync)
        self.assertIn("waitFlags |= NTASI_KMD_SYNCOBJ_WAIT_AVAILABLE", self.sync)
        self.assertIn("WAIT_DEADLINE's deadline_nsec is a scheduler hint", self.sync)
        self.assertIn("timeout_nsec alone", self.sync)

    def test_wait_sources_are_linked_in_both_arm64_builds(self):
        for source in ("sync_wait.c", "agx_sync_wait.c"):
            self.assertIn(source, self.project)
            self.assertIn(source, self.cross_build)
        self.assertIn("agx-sync-wait-core", (GPU / "tests/run-host-tests.sh").read_text())


if __name__ == "__main__":
    unittest.main()
