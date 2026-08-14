import pathlib
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
PROBE = ROOT / "gpu" / "vkprobe" / "d3d11probe.c"
LADDER = ROOT / "tools" / "internal" / "driver" / "run-d3d11-cross-pipe-ladder.sh"


class D3D11CrossPipeLadderTests(unittest.TestCase):
    def test_probe_splits_workloads_and_delays_only_after_verified_map(self):
        source = PROBE.read_text()
        compute_verified = source.index("VERIFIED Out[i] == 3i")
        delay = source.index("Sleep(g_inter_rung_delay_ms)")
        graphics = source.index("-- rung 5: graphics --")
        self.assertLess(compute_verified, delay)
        self.assertLess(delay, graphics)
        self.assertIn("--compute-only", source)
        self.assertIn("--graphics-only", source)
        self.assertIn("--create-only", source)
        self.assertIn("J414S_D3D11_CREATE_ONLY_PASS", source)
        self.assertLess(source.index("J414S_D3D11_CREATE_ONLY_PASS"),
                        source.index("ID3D11Device_QueryInterface"))
        self.assertIn("--setup-only", source)
        self.assertIn("--direct-dxvk", source)
        self.assertIn("--preload-icd", source)
        self.assertIn("LoadLibraryExA(g_preload_icd_path", source)
        self.assertLess(source.index("LoadLibraryExA(g_preload_icd_path"),
                        source.index("load_from_dir(g_direct_dxvk_dir"))
        self.assertIn("DIRECT renamed DXVK + Honeykrisp on AGX (no Triton)", source)
        self.assertLess(source.index("J414S_D3D11_COMPUTE_SETUP_ONLY_PASS"),
                        source.index("ID3D11DeviceContext_Dispatch"))
        self.assertLess(source.index("J414S_D3D11_GRAPHICS_SETUP_ONLY_PASS"),
                        source.index("ID3D11DeviceContext_Draw"))
        self.assertIn("J414S_D3D11_INTER_RUNG_DELAY_COMPLETE", source)
        self.assertIn("GetDeviceRemovedReason(compute)", source)
        self.assertIn("GetDeviceRemovedReason(graphics)", source)
        self.assertIn("value > 60000ul", source)

    def test_ladder_is_fail_closed_and_orders_fresh_device_abis(self):
        source = LADDER.read_text()
        rungs = [
            "run_rung graphics-only",
            "run_rung compute-only",
            "run_rung split-graphics",
            "run_rung combined",
            "run_rung delayed-combined",
        ]
        offsets = [source.index(rung) for rung in rungs]
        self.assertEqual(offsets, sorted(offsets))
        self.assertIn(r"Stop-Process -Id \$p.Id -Force", source)
        self.assertIn("J414S_D3D11_LADDER_TIMEOUT", source)
        self.assertIn("stopped ladder", source)
        self.assertIn("--paging-diagnostics", source)
        self.assertIn("J414S_D3D11_SYSTEM_UMD_PASS --system-hardware --inter-rung-delay-ms", source)
        self.assertIn("J414S_D3D11_INTER_RUNG_DELAY_COMPLETE ms=$delay_ms", source)


if __name__ == "__main__":
    unittest.main()
