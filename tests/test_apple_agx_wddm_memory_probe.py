import pathlib
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE = ROOT / "drivers/AppleAgxWddm/tools/agxw-memory-probe.c"
BUILD = ROOT / "drivers/AppleAgxWddm/tools/build-memory-probe-macos.sh"
HARNESS = ROOT / "drivers/AppleAgxWddm/tools/run-memory-probe.ps1"


class AppleAgxWddmMemoryProbeContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text(encoding="utf-8")
        cls.build = BUILD.read_text(encoding="utf-8")
        cls.harness = HARNESS.read_text(encoding="utf-8")

    def test_uses_only_dxgkrnl_d3dkmt_memory_path(self):
        required = (
            "D3DKMTEnumAdapters2",
            "D3DKMTQueryAdapterInfo",
            "D3DKMTCreateDevice",
            "D3DKMTCreatePagingQueue",
            "D3DKMTReserveGpuVirtualAddress",
            "D3DKMTCreateAllocation2",
            "D3DKMTMakeResident",
            "D3DKMTMapGpuVirtualAddress",
            "D3DKMTLock2",
            "D3DKMTUnlock2",
            "D3DKMTFreeGpuVirtualAddress",
            "D3DKMTDestroyAllocation2",
        )
        for name in required:
            self.assertIn(name, self.source)
        self.assertNotIn("AGXKMD", self.source)
        self.assertNotIn("DeviceIoControl", self.source)

    def test_selects_adapter_by_contract_identity(self):
        for token in (
            "AGXW_ADAPTER_IDENTITY_MAGIC",
            "AGXW_ADAPTER_IDENTITY_VERSION",
            "AGXW_CONTRACT_VERSION",
            "AGXW_PARAMS_GLOBAL_SIZE",
            "KMTQAITYPE_UMDRIVERPRIVATE",
        ):
            self.assertIn(token, self.source)

    def test_pins_native_uat_page_and_exact_nonzero_va(self):
        self.assertIn("#define PROBE_BYTES UINT64_C(0x10000)", self.source)
        self.assertIn("#define PROBE_GPU_VA UINT64_C(0x0000000100000000)", self.source)
        self.assertIn("reserved_va != PROBE_GPU_VA", self.source)
        self.assertIn("map.VirtualAddress != PROBE_GPU_VA", self.source)
        self.assertIn("PROBE_BYTES / AGXW_PAGE_SIZE", self.source)
        self.assertIn("AGXW_PAGE_BITS", self.source)

    def test_replays_honeykrisp_exact_split_vm_reservation(self):
        for token in (
            '"--honeykrisp-vm"',
            "AGXW_VM_USER_START",
            "AGXW_VM_KERNEL_CARVEOUT_BASE",
            "AGXW_VM_KERNEL_CARVEOUT_SIZE",
            "HONEYKRISP_KERNEL_START",
            '"honeykrisp_reserve_low"',
            '"honeykrisp_reserve_high"',
            "AGXW_HONEYKRISP_VM_PROBE_PASS",
        ):
            self.assertIn(token, self.source)
        self.assertIn("reserve.VirtualAddress", self.source)
        self.assertIn("honeykrisp_reserved[i]", self.source)

    def test_replays_get_params_escape_with_raw_status(self):
        for token in (
            '"--get-params"',
            "D3DKMT_ESCAPE_DRIVERPRIVATE",
            "D3DKMTEscape(&escape)",
            '" escape_status=%" PRId32',
            "AGXW_GET_PARAMS_PROBE_PASS",
        ):
            self.assertIn(token, self.source)

    def test_waits_are_bounded_and_teardown_is_complete(self):
        self.assertIn("#define PROBE_TIMEOUT_MS UINT64_C(5000)", self.source)
        self.assertIn("GetTickCount64() >= deadline", self.source)
        self.assertIn("Sleep(1)", self.source)
        order = [
            self.source.index("D3DKMTUnlock2(&unlock)"),
            self.source.index("D3DKMTFreeGpuVirtualAddress(&free_va)"),
            self.source.index("D3DKMTDestroyAllocation2(&destroy_allocation)"),
            self.source.index("D3DKMTDestroyPagingQueue(&destroy_queue)"),
            self.source.index("D3DKMTDestroyDevice(&destroy_device)"),
        ]
        self.assertEqual(order, sorted(order))

    def test_build_audits_arm64_and_gdi32_import(self):
        self.assertIn("IMAGE_FILE_MACHINE_ARM64", self.build)
        self.assertIn("GDI32.dll", self.build)
        self.assertIn("-lgdi32", self.build)
        self.assertIn("grep -qi 'AGXKMD'", self.build)

    def test_harness_is_bounded_and_semantic(self):
        self.assertIn("[ValidateRange(1, 30)]", self.harness)
        self.assertIn("Start-Sleep -Milliseconds 100", self.harness)
        self.assertIn("$reap.ElapsedMilliseconds -lt 1000", self.harness)
        self.assertNotIn("Wait-Process", self.harness.replace(
            "unbounded Wait-Process", "").replace(
            "not the unbounded Wait-Process", ""))
        self.assertIn("if ($process.HasExited)", self.harness)
        self.assertIn("$process.WaitForExit()", self.harness)
        self.assertIn("[int]$process.ExitCode", self.harness)
        self.assertIn(
            "[string](Get-Content -LiteralPath $out -Raw)", self.harness)
        self.assertIn(
            "[string](Get-Content -LiteralPath $err -Raw)", self.harness)
        self.assertLess(
            self.harness.index("if ($process.HasExited)"),
            self.harness.index("$process.WaitForExit()"))
        for stage in (
            "identity", "create_device", "create_paging_queue",
            "reserve_gpu_va", "create_allocation", "make_resident",
            "map_gpu_va", "cpu_verify",
        ):
            self.assertIn("'" + stage + "'", self.harness)
        self.assertIn("AGXW_MEMORY_PROBE_PASS", self.harness)
        self.assertIn("probe_sha256", self.harness)


if __name__ == "__main__":
    unittest.main()
