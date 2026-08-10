import pathlib
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
PATCH_PATH = (
    ROOT
    / "gpu/honeykrisp-port/patches/0041-bind-GPUVA-updates-to-WDDM-context.patch"
)
NOWAIT_PATCH_PATH = (
    ROOT
    / "gpu/honeykrisp-port/patches/0042-use-nonblocking-GPUVA-interlock.patch"
)
BUILD_PATH = ROOT / "gpu/honeykrisp-port/build-windows.sh"


class HoneykrispD3dkmtGpuVaContextContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.patch = PATCH_PATH.read_text(encoding="utf-8")
        cls.nowait_patch = NOWAIT_PATCH_PATH.read_text(encoding="utf-8")
        cls.added = "\n".join(
            line[1:]
            for line in cls.patch.splitlines()
            if line.startswith("+") and not line.startswith("+++")
        )
        cls.build = BUILD_PATH.read_text(encoding="utf-8")

    def test_real_context_and_private_monitored_fence_are_owned(self):
        for token in (
            "agx_kmt_handle va_context;",
            "agx_kmt_handle va_fence;",
            "const volatile uint64_t *va_fence_cpu;",
            "uint64_t va_fence_next;",
            ".Type = AGX_KMT_SYNC_MONITORED_FENCE",
            ".InitialFenceValue = 0",
            "CreateContextVirtual(&create)",
            ".flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK",
            ".usc_exec_base = ws->policy.usc_base",
        ):
            self.assertIn(token, self.added)

        init_start = self.patch.index("+d3dkmt_va_update_init(")
        bind_start = self.patch.index(" d3dkmt_bo_bind(", init_start)
        init = self.patch[init_start:bind_start]
        self.assertNotIn("AGX_KMT_CREATECONTEXT_SYNCHRONIZATIONONLY", init)

    def test_update_uses_exact_context_fence_n_to_n_plus_one_contract(self):
        for token in (
            ".hContext = ws->va_context",
            ".hFenceObject = ws->va_fence",
            "uint64_t completion_value = fence_value + 1",
            "ws->va_fence_next = completion_value",
            "agx_d3dkmt_wait_fence(ws, ws->va_fence, completion_value",
        ):
            self.assertIn(token, self.added)
        self.assertIn(".FenceValue = fence_value", self.patch)
        self.assertNotIn("++dev->next_blob_id", self.added)
        self.assertNotIn(".hFenceObject = ws->paging_fence", self.added)

        call = self.patch.index("UpdateGpuVirtualAddress(&update)")
        commit = self.added.index("ws->va_fence_next = completion_value")
        wait = self.added.index("agx_d3dkmt_wait_fence(", commit)
        self.assertLess(call, self.patch.index("+      ws->va_fence_next"))
        self.assertLess(commit, wait)

    def test_context_exists_before_first_bind_and_tears_down_before_device(self):
        policy = self.patch.index("ws->policy.usc_base = dev->shader_base")
        create = self.patch.index("d3dkmt_va_update_init(ws)", policy)
        self.assertLess(policy, create)

        teardown = self.patch.index("+   if (ws->va_context != 0)")
        destroy_context = self.patch.index("DestroyContext(&dc)", teardown)
        destroy_fence = self.patch.index(
            "DestroySynchronizationObject(&ds)", destroy_context
        )
        free_va = self.patch.index("for (uint32_t i = 0; i < ws->va_count", teardown)
        self.assertLess(destroy_context, destroy_fence)
        self.assertLess(destroy_fence, free_va)

    def test_build_applies_context_fix_after_failure_diagnostic(self):
        diagnostic = self.build.index("0040-log-D3DKMT-UpdateGpuVA-failure.patch")
        fix = self.build.index("0041-bind-GPUVA-updates-to-WDDM-context.patch")
        nowait = self.build.index("0042-use-nonblocking-GPUVA-interlock.patch")
        self.assertLess(diagnostic, fix)
        self.assertLess(fix, nowait)
        self.assertIn("0030 through 0042", self.build)

    def test_dedicated_va_context_skips_only_the_unowned_input_wait(self):
        self.assertIn(".Flags = 1u", self.nowait_patch)
        self.assertIn("D3DKMT_UPDATEGPUVIRTUALADDRESS::DoNotWait", self.nowait_patch)
        self.assertIn("agx_d3dkmt_wait_fence", self.nowait_patch)
        self.assertIn("+                                  10000u);", self.nowait_patch)
        self.assertIn("-                                  AGX_D3DKMT_INFINITE);", self.nowait_patch)


if __name__ == "__main__":
    unittest.main()
