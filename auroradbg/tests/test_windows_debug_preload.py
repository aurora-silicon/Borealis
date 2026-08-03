import tempfile
import sys
import unittest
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


if __name__ == "__main__":
    unittest.main()
