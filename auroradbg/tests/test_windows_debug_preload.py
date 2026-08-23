# Copyright (c) 2026 Aurora Silicon

import tempfile
import sys
import unittest
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path

from auroradbg.windows import DIAGNOSTICS
from auroradbg.windows_debug_preload import BUILTIN_SOURCE, WINDOWS_READERS, load


class WindowsDebugPreloadTests(unittest.TestCase):
    def test_every_advertised_legacy_debug_reader_is_preloaded(self):
        advertised = {
            diagnostic.method for diagnostic in DIAGNOSTICS.values()
            if diagnostic.scope == "debug"
        }
        self.assertEqual(advertised - set(WINDOWS_READERS), set())

    def test_loads_reader_dependencies_without_module_scope_mutations(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "tools" / "debug.py"
            source.parent.mkdir()
            source.write_text(
                "MUTATED = False\n"
                "LITERAL = 7\n"
                "_WLAN_PTE_OFFSET_MASK = ((1 << 40) - 1) & ~((1 << 10) - 1)\n"
                "def helper(): return LITERAL\n"
                "def win_pnp(pattern=None, limit=50): return helper()\n"
                "def win_push(va, size, path, target=None): return helper()\n"
                "def win_wireless_dart(): return _WLAN_PTE_OFFSET_MASK\n"
                "MUTATED = dangerous_call()\n"
            )
            namespace = {}

            result = load(namespace, source)

            self.assertIn("win_pnp", result["loaded"])
            self.assertIn("win_push", result["loaded"])
            self.assertEqual(namespace["win_pnp"](), 7)
            self.assertEqual(
                namespace["win_wireless_dart"](),
                ((1 << 40) - 1) & ~((1 << 10) - 1),
            )
            self.assertFalse(namespace["MUTATED"])

    def test_builtin_snapshot_is_self_contained_and_exports_every_reader(self):
        namespace = {}
        proxyclient = Path(__file__).resolve().parents[2] / "m1n1" / "proxyclient"
        sys.path.insert(0, str(proxyclient))
        try:
            result = load(
                namespace, repository=Path(__file__).resolve().parents[1]
            )
        finally:
            sys.path.remove(str(proxyclient))

        self.assertEqual(Path(result["source"]), BUILTIN_SOURCE)
        self.assertEqual(result["missing"], [])
        self.assertEqual(set(result["loaded"]), set(WINDOWS_READERS))
        self.assertEqual(namespace["_PDB_GLOB"], "build/**/ntkrnlmp.pdb")
        self.assertEqual(
            namespace["_OUT"],
            Path(__file__).resolve().parents[1] / "build" / "debug-snapshots",
        )

    def test_native_aic_owner_is_proven_by_exact_callbacks_not_known_type(self):
        namespace = {}
        proxyclient = Path(__file__).resolve().parents[2] / "m1n1" / "proxyclient"
        sys.path.insert(0, str(proxyclient))
        try:
            load(namespace, repository=Path(__file__).resolve().parents[1])
        finally:
            sys.path.remove(str(proxyclient))

        kernel_base = 0xFFFFF80010000000
        selected = 0xFFFFF7E800015000
        image_base = 0x180000000
        module = {"base": 0xFFFFF8000F260000, "size": 0x70000}
        symbols = {}
        u64 = {
            kernel_base + namespace["_NTASI_SELECTED_INTERRUPT_CONTROLLER_RVA"]: selected,
            selected + namespace["_NTASI_REGISTERED_INTERNAL_DATA_OFFSET"]:
                module["base"] + 0x64000,
        }
        for index, (_label, offset, symbol) in enumerate(
            namespace["_NTASI_AIC_NATIVE_CALLBACKS"]
        ):
            symbol_va = symbols.setdefault(
                symbol, image_base + 0x3000 + index * 0x100
            )
            u64[selected + offset] = module["base"] + symbol_va - image_base
        u32 = {
            selected + namespace["_NTASI_REGISTERED_KNOWN_TYPE_OFFSET"]: 4,
            selected + namespace["_NTASI_REGISTERED_CAPABILITIES_OFFSET"]: 0x72,
            selected + namespace["_NTASI_REGISTERED_UNIT_ID_OFFSET"]: 0,
        }
        namespace["_kernel_base"] = lambda: (kernel_base, None)
        namespace["_is_kernel_pointer"] = lambda address: address == selected
        namespace["_u64"] = lambda address: u64.get(address)
        namespace["_u32"] = lambda address: u32.get(address)

        with redirect_stdout(StringIO()):
            report = namespace["_msi_halext_native_controller"](
                module, symbols, image_base
            )

        self.assertTrue(report["native_callback_owner"])
        self.assertTrue(report["preserved_gic_shell"])
        self.assertTrue(all(item["exact"] for item in report["callbacks"].values()))


if __name__ == "__main__":
    unittest.main()
