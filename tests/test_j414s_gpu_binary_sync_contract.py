import pathlib
import unittest


REPO = pathlib.Path(__file__).resolve().parents[1]
IOCTL_SYNC = (
    REPO / "drivers" / "AppleAgxGpu" / "src" / "driver" / "ioctl_sync.c"
)
COMPLETION = (
    REPO / "drivers" / "AppleAgxGpu" / "src" / "driver" / "completion.c"
)


class J414sGpuBinarySyncContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = IOCTL_SYNC.read_text(encoding="utf-8")
        cls.completion = COMPLETION.read_text(encoding="utf-8")

    def function_body(self, name: str, next_name: str) -> str:
        start = self.source.index(name)
        end = self.source.index(next_name, start)
        return self.source[start:end]

    def test_signal_reset_array_preflights_before_any_mutation(self):
        body = self.function_body(
            "AgxkmdSyncobjArrayApply(",
            "AgxkmdIoctlSyncobjSignal(",
        )

        sync_lock = body.index("WdfSpinLockAcquire(Dev->SyncLock)")
        async_lock = body.index("WdfSpinLockAcquire(Dev->AsyncLock)")
        reset_preflight = body.index("agxkmd_async_binary_reset_preflight(")
        signal_preflight = body.index("agxkmd_async_binary_mutation_preflight(")
        mutation_loop = body.index(
            "for (i = 0; i < args->count_handles; i++) {",
            signal_preflight + 1,
        )
        forget = body.index("agxkmd_async_forget_handle(", mutation_loop)
        signal = body.index("agxkmd_async_binary_signal_replace(")
        reset = body.index("ntasi_kmd_syncobj_reset(")

        self.assertLess(sync_lock, async_lock)
        self.assertLess(async_lock, reset_preflight)
        self.assertLess(reset_preflight, signal_preflight)
        self.assertLess(signal_preflight, mutation_loop)
        self.assertLess(mutation_loop, signal)
        self.assertLess(mutation_loop, forget)
        self.assertLess(forget, reset)
        self.assertLess(mutation_loop, reset)
        self.assertIn(
            "int rc = Reset ?\n"
            "            agxkmd_async_binary_reset_preflight(",
            body,
        )
        self.assertIn("AGXKMD_ASYNC_ERR_BUSY", self.source)
        self.assertNotIn("int (*Op)", body)

    def test_deferred_destroy_forgets_identity_before_handle_reuse(self):
        start = self.completion.index(
            "/* A closing file cannot free an output object"
        )
        end = self.completion.index("*OutSucceeded =", start)
        body = self.completion[start:end]

        destroy = body.index("ntasi_kmd_syncobj_destroy(")
        async_lock = body.index("WdfSpinLockAcquire(Dev->AsyncLock)")
        forget = body.index("agxkmd_async_forget_handle(")
        async_unlock = body.index("WdfSpinLockRelease(Dev->AsyncLock)")
        forget_failure = body.index("if (forgetRc != AGXKMD_ASYNC_OK)")
        clear_mask = body.index("Dev->DeferredSyncDestroyMask &= ~bit")

        self.assertLess(destroy, async_lock)
        self.assertLess(async_lock, forget)
        self.assertLess(forget, async_unlock)
        self.assertLess(async_unlock, forget_failure)
        self.assertLess(forget_failure, clear_mask)
        self.assertIn(
            "if (forgetRc != AGXKMD_ASYNC_OK) {\n"
            "                /* Close the destroy->identity ABA before dropping SyncLock.\n"
            "                 * SYNCOBJ_CREATE rechecks this latch under the same lock, so\n"
            "                 * no other file can recycle the freed numeric slot while its\n"
            "                 * stale AsyncBridge identity remains reachable. */\n"
            "                (VOID)InterlockedExchange(\n"
            "                    &Dev->CompletionPathPoisoned, 1);\n"
            "                Dev->FirmwareBooted = FALSE;\n"
            "                status = STATUS_DEVICE_CONFIGURATION_ERROR;\n"
            "                goto unlock;\n"
            "            }",
            body,
        )
        self.assertIn(
            "(Dev->DeferredSyncDestroyMask & bit) != 0 &&", body
        )

    def test_explicit_destroy_detaches_busy_handle_and_reaps_privately(self):
        body = self.function_body(
            "AgxkmdIoctlSyncobjDestroy(",
            "AgxkmdSyncobjArrayApply(",
        )
        busy = body.index("rc == NTASI_KMD_SYNCOBJ_ERR_BUSY")
        defer = body.index("Dev->DeferredSyncDestroyMask |=", busy)
        success = body.index("rc = NTASI_KMD_SYNCOBJ_OK", defer)
        ownership = body.index("FileCtx->OwnedSyncHandles[i]", success)

        self.assertLess(busy, defer)
        self.assertLess(defer, success)
        self.assertLess(success, ownership)
        self.assertNotIn("STATUS_DEVICE_BUSY", body)

        reaper_start = self.source.index(
            "AgxkmdReapDeferredSyncDestroys("
        )
        reaper_end = self.source.index(
            "AgxkmdIoctlSyncobjCreate(", reaper_start
        )
        reaper = self.source[reaper_start:reaper_end]
        destroy = reaper.index("ntasi_kmd_syncobj_destroy(")
        forget = reaper.index("agxkmd_async_forget_handle(")
        clear = reaper.index("Dev->DeferredSyncDestroyMask &= ~bit")
        self.assertLess(destroy, forget)
        self.assertLess(forget, clear)
        self.assertIn("NTASI_KMD_SYNCOBJ_ERR_BUSY", reaper)
        self.assertIn("AgxkmdSyncobjPoisonIdentityFailure(", reaper)

        poison_start = self.source.index(
            "AgxkmdSyncobjPoisonIdentityFailure("
        )
        poison_end = self.source.index(
            "\nVOID\nAgxkmdReapDeferredSyncDestroys(", poison_start
        )
        poison = self.source[poison_start:poison_end]
        self.assertIn("CompletionPathPoisoned, 1", poison)
        self.assertIn("Dev->FirmwareBooted = FALSE", poison)

        create = self.function_body(
            "AgxkmdIoctlSyncobjCreate(",
            "AgxkmdIoctlSyncobjDestroy(",
        )
        lock = create.index("WdfSpinLockAcquire(Dev->SyncLock)")
        poison_recheck = create.index("CompletionPathPoisoned", lock)
        allocate = create.index("ntasi_kmd_syncobj_create(", poison_recheck)
        self.assertLess(lock, poison_recheck)
        self.assertLess(poison_recheck, allocate)
        self.assertIn("return STATUS_DEVICE_REMOVED", create)

    def test_direct_signal_replaces_then_refreshes_only_remaining_edges(self):
        body = self.function_body(
            "AgxkmdSyncobjArrayApply(",
            "AgxkmdIoctlSyncobjSignal(",
        )

        replace = body.index("agxkmd_async_binary_signal_replace(")
        refresh = body.index("agxkmd_async_refresh(")
        kick = body.index("AgxkmdAsyncSubmissionKick(Dev)")

        self.assertLess(replace, refresh)
        self.assertLess(refresh, kick)
        self.assertIn("if (NT_SUCCESS(status) && !Reset)", body)

    def test_binary_transfer_destination_is_gated_and_detached(self):
        body = self.function_body(
            "AgxkmdIoctlSyncobjTransfer(",
            "AgxkmdSyncobjWaitEvaluate(",
        )

        sync_lock = body.index("WdfSpinLockAcquire(Dev->SyncLock)")
        async_lock = body.index("WdfSpinLockAcquire(Dev->AsyncLock)")
        classify = body.index("args->dst_point == 0")
        preflight = body.index("agxkmd_async_binary_mutation_preflight(")
        transfer = body.index("ntasi_kmd_syncobj_transfer(")
        forget = body.index("agxkmd_async_forget_handle(")
        refresh = body.index("agxkmd_async_refresh(")

        self.assertLess(sync_lock, async_lock)
        self.assertLess(async_lock, classify)
        self.assertLess(classify, preflight)
        self.assertLess(preflight, transfer)
        self.assertLess(transfer, forget)
        self.assertLess(forget, refresh)
        self.assertIn(
            "kind !=\n            NTASI_KMD_SYNCOBJ_TIMELINE", body
        )


if __name__ == "__main__":
    unittest.main()
