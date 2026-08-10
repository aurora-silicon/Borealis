import pathlib
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
PATCH_PATH = ROOT / "gpu/honeykrisp-port/patches/0014-winsys-d3dkmt.patch"
CONTRACT_PATH = ROOT / "drivers/AppleAgxWddm/CONTRACT.md"


class HoneykrispD3dkmtSubmitSyncContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.patch = PATCH_PATH.read_text(encoding="utf-8")
        cls.contract = CONTRACT_PATH.read_text(encoding="utf-8")
        start = cls.patch.index("+d3dkmt_submit(")
        end = cls.patch.index("+/* --------------------------------", start)
        cls.submit = cls.patch[start:end]

    def test_gpu_packet_order_is_wait_submit_signal(self):
        wait = self.submit.index("WaitForSynchronizationObjectFromGpu(&wait)")
        submit = self.submit.index("SubmitCommand(&cmd)")
        signal = self.submit.index("SignalSynchronizationObjectFromGpu(&signal)")
        self.assertLess(wait, submit)
        self.assertLess(submit, signal)

    def test_kmd_private_blob_contains_no_dxgkrnl_sync_handles(self):
        self.assertIn(".PrivateDriverDataSize = sizeof(priv)", self.submit)
        self.assertIn(".in_sync_count = 0", self.submit)
        self.assertIn(".out_sync_count = 0", self.submit)
        self.assertNotIn("uint8_t *blob", self.submit)
        self.assertNotIn("struct agxw_sync *out_syncs", self.submit)
        self.assertNotIn(".out_sync_count = n_sig", self.submit)

    def test_outputs_and_staging_retire_use_one_ordered_signal_packet(self):
        for token in (
            "signals[n_sig] = e->kmt",
            "signal_values[n_sig] = v",
            "signals[n_sig] = ctx->fence",
            "signal_values[n_sig] = retire",
            ".ObjectCount = n_sig",
            ".ObjectHandleArray = signals",
            ".MonitoredFenceValueArray = signal_values",
        ):
            self.assertIn(token, self.submit)

    def test_staging_is_retired_only_after_signal_packet_is_queued(self):
        signal = self.submit.index("SignalSynchronizationObjectFromGpu(&signal)")
        retire = self.submit.index("ctx->staging_retire[staging_slot] = retire")
        self.assertLess(signal, retire)
        self.assertIn(
            "agx_d3dkmt_mark_completion_unknown(ws, ctx)",
            self.submit[signal:retire],
        )

    def test_all_post_reservation_failures_poison_the_context(self):
        wait = self.submit.index("WaitForSynchronizationObjectFromGpu(&wait)")
        submit = self.submit.index("SubmitCommand(&cmd)")
        signal = self.submit.index("SignalSynchronizationObjectFromGpu(&signal)")
        end = self.submit.index("ctx->staging_retire[staging_slot] = retire")
        for begin, finish in ((wait, submit), (submit, signal)):
            self.assertIn(
                "agx_d3dkmt_mark_device_lost(ws, ctx)",
                self.submit[begin:finish],
            )
        self.assertIn(
            "agx_d3dkmt_mark_completion_unknown(ws, ctx)",
            self.submit[signal:end],
        )

    def test_validator_runs_before_any_epoch_or_fence_reservation(self):
        validate = self.submit.index("agxw_submit_private_validate")
        epoch = self.submit.index("e->last_request = v")
        retire = self.submit.index("retire = ++ctx->fence_next")
        self.assertLess(validate, epoch)
        self.assertLess(validate, retire)

    def test_reserved_sync_generations_fail_stop_the_whole_winsys(self):
        self.assertIn("ws->device_lost = true", self.patch)
        self.assertIn("if (ws->device_lost", self.submit)

        sync_start = self.patch.index("+d3dkmt_wait_common(")
        sync_end = self.patch.index("+d3dkmt_sync_provider_finalize(", sync_start)
        sync = self.patch[sync_start:sync_end]
        self.assertGreaterEqual(sync.count("if (ws->device_lost)"), 5)
        self.assertGreaterEqual(
            sync.count("agx_d3dkmt_mark_device_lost(ws, NULL)"), 4
        )

    def test_context_and_staging_slot_are_pinned_during_submit(self):
        acquire = self.submit.index("ctx->submit_refs = 1")
        capture = self.submit.index("staging_slot = ctx->staging_slot")
        release = self.submit.index("ctx->submit_refs = 0")
        self.assertLess(acquire, capture)
        self.assertLess(capture, release)
        self.assertIn("ws->active_submits++", self.submit[acquire:release])
        self.assertIn("ws->active_submits--", self.submit[release:])

        queue_destroy = self.patch.index("+d3dkmt_queue_destroy(")
        queue_destroy_end = self.patch.index("+/*\n+ * GET_TIME", queue_destroy)
        self.assertIn(
            "if (ctx->submit_refs != 0",
            self.patch[queue_destroy:queue_destroy_end],
        )

    def test_unknown_completion_is_retained_until_adapter_teardown(self):
        queue_destroy = self.patch.index("+d3dkmt_queue_destroy(")
        queue_destroy_end = self.patch.index("+/*\n+ * GET_TIME", queue_destroy)
        destroy = self.patch[queue_destroy:queue_destroy_end]
        self.assertIn("ctx->completion_unknown", destroy)
        self.assertLess(
            destroy.index("ctx->completion_unknown"),
            destroy.index("struct agx_d3dkmt_ctx local = *ctx"),
        )

        close = self.patch.index("+agx_d3dkmt_close_device(")
        close_end = self.patch.index("+agx_d3dkmt_device_luid(", close)
        teardown = self.patch[close:close_end]
        self.assertIn(".hContext = ws->xfer_ctx", teardown)
        self.assertIn("agx_bo_unreference(dev, ws->ctxs[i].staging[slot])", teardown)
        xfer_destroy = teardown.index("ws->fns.DestroyContext(&dc)")
        destroy_context = teardown.index(
            "ws->fns.DestroyContext(&dc)", xfer_destroy + 1
        )
        release_staging = teardown.index("agx_bo_unreference")
        destroy_fence = teardown.index("ws->fns.DestroySynchronizationObject(&ds)")
        self.assertLess(destroy_context, release_staging)
        self.assertLess(release_staging, destroy_fence)

    def test_documented_public_sequence_matches_implementation(self):
        self.assertIn(
            "`D3DKMTSignalSynchronizationObjectFromGpu` after `SubmitCommand`",
            self.contract,
        )


if __name__ == "__main__":
    unittest.main()
