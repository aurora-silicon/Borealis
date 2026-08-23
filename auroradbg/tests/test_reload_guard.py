# Copyright (c) 2026 Aurora Silicon

"""Execution tests for the hot-reload import guard.

Every "does the guard actually catch it?" test here breaks a real copy of the
package and requires the sweep to report the broken file, rather than asserting
that the guard's source mentions the right words.  The historical failures this
file exists for both looked like passes: a fully green suite that imported
``boot``/``cli``/``config`` but never ``service``, and a check that reported
"syntax OK" unconditionally.
"""

import shutil
import tempfile
import unittest
from pathlib import Path

from auroradbg.reload_guard import (
    EXEMPT_MARKER,
    ImportFailure,
    ImportSweep,
    ReloadGuard,
    package_root,
    sweep_package_imports,
)

PACKAGE_DIR = package_root() / "auroradbg"


def copy_package(destination: Path) -> Path:
    """A byte copy of the real package, minus caches, ready to be broken."""
    shutil.copytree(
        PACKAGE_DIR,
        destination / "auroradbg",
        ignore=shutil.ignore_patterns("__pycache__"),
    )
    return destination / "auroradbg"


def append_and_locate(path: Path, snippet: str, marker: str) -> int:
    text = path.read_text(encoding="utf-8") + snippet
    path.write_text(text, encoding="utf-8")
    return text.splitlines().index(marker) + 1


class ImportSweepTests(unittest.TestCase):
    def test_discovery_is_pkgutil_over_the_tree_not_a_curated_list(self):
        """A module added tomorrow must be swept without registering it."""
        sweep = sweep_package_imports()
        on_disk = {
            f"auroradbg.{path.stem}" for path in PACKAGE_DIR.glob("*.py")
            if path.stem != "__init__"
        }

        self.assertEqual(set(sweep.modules), on_disk)

    def test_every_module_imports_including_the_daemon_core(self):
        """The smoke test the suite lacked.

        ``service`` is named explicitly because its absence is the exact
        historical gap: a syntactically broken daemon core passed a fully green
        run, since nothing in the suite ever imported it.
        """
        sweep = sweep_package_imports()

        self.assertIsNone(sweep.failure)
        for module in (
            "auroradbg.service", "auroradbg.daemon", "auroradbg.boot",
            "auroradbg.cli", "auroradbg.config",
        ):
            self.assertIn(module, sweep.imported)

    def test_a_type_error_in_a_parseable_daemon_core_fails_the_sweep(self):
        """Parsing is not enough: this file compiles and still kills ABG."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            package = copy_package(root)
            line = append_and_locate(
                package / "service.py",
                "\n\nclass _BrokenAtImport(1):\n    pass\n",
                "class _BrokenAtImport(1):",
            )
            self.assertIsNotNone(
                __import__("ast").parse(
                    (package / "service.py").read_text(encoding="utf-8")
                ),
                "the injected breakage must still parse, or this test is "
                "proving something weaker than it claims",
            )

            sweep = sweep_package_imports(root=root)

            self.assertFalse(sweep.ok)
            self.assertEqual(Path(sweep.failure.file).name, "service.py")
            self.assertEqual(sweep.failure.line, line)
            self.assertIn("TypeError", sweep.failure.reason)

    def test_a_syntax_error_in_the_daemon_core_fails_the_sweep(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            package = copy_package(root)
            line = append_and_locate(
                package / "service.py",
                "\n\ndef broken(:\n    pass\n",
                "def broken(:",
            )

            sweep = sweep_package_imports(root=root)

            self.assertFalse(sweep.ok)
            self.assertEqual(Path(sweep.failure.file).name, "service.py")
            self.assertEqual(sweep.failure.line, line)
            self.assertIn("SyntaxError", sweep.failure.reason)

    def test_every_exempt_module_carries_its_own_declaration(self):
        sweep = sweep_package_imports()

        self.assertTrue(sweep.exempt, "the exemption path must stay exercised")
        for name, reason in sweep.exempt.items():
            path = PACKAGE_DIR / f"{name.rsplit('.', 1)[-1]}.py"
            source = path.read_text(encoding="utf-8")
            self.assertIn(EXEMPT_MARKER, source, f"{name} has no declaration")
            self.assertTrue(reason.strip())
            self.assertNotIn(name, sweep.imported)

    def test_the_exemption_reason_is_read_from_the_declaring_file(self):
        """Not from any table inside the guard: edit the file, see the edit."""
        sentinel = "sentinel reason produced by test_reload_guard"
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            package = copy_package(root)
            plugin = package / "m1n1_plugin.py"
            body = plugin.read_text(encoding="utf-8")
            head, _, tail = body.partition(f"{EXEMPT_MARKER} = (")
            _, _, rest = tail.partition(")\n")
            plugin.write_text(
                f'{head}{EXEMPT_MARKER} = "{sentinel}"\n{rest}', encoding="utf-8"
            )

            sweep = sweep_package_imports(root=root)

            self.assertTrue(sweep.ok, sweep.failure)
            self.assertEqual(sweep.exempt["auroradbg.m1n1_plugin"], sentinel)

    def test_an_undeclared_unimportable_module_is_not_silently_skipped(self):
        """Proves the exemption is the file's declaration, not a name list."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            package = copy_package(root)
            plugin = package / "m1n1_plugin.py"
            source = plugin.read_text(encoding="utf-8")
            self.assertIn(EXEMPT_MARKER, source)
            plugin.write_text(
                source.replace(EXEMPT_MARKER, "_REMOVED_DECLARATION"),
                encoding="utf-8",
            )

            sweep = sweep_package_imports(root=root)

            self.assertFalse(sweep.ok)
            self.assertEqual(sweep.failure.module, "auroradbg.m1n1_plugin")
            self.assertIn("NameError", sweep.failure.reason)

    def test_an_exempt_module_is_still_required_to_compile(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            package = copy_package(root)
            line = append_and_locate(
                package / "m1n1_plugin.py",
                "\n\ndef broken(:\n    pass\n",
                "def broken(:",
            )

            sweep = sweep_package_imports(root=root)

            self.assertFalse(sweep.ok)
            self.assertEqual(Path(sweep.failure.file).name, "m1n1_plugin.py")
            self.assertEqual(sweep.failure.line, line)

    def test_a_package_resolving_outside_the_candidate_tree_is_refused(self):
        """An editable .pth must not let the probe report on the wrong tree."""
        with tempfile.TemporaryDirectory() as directory:
            sweep = sweep_package_imports(root=Path(directory))

            self.assertFalse(sweep.ok)
            self.assertIn("ImportResolutionError", sweep.failure.reason)

    def test_a_module_that_blocks_at_import_is_bounded_not_hung(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            package = root / "auroradbg"
            package.mkdir()
            (package / "__init__.py").write_text("", encoding="utf-8")
            (package / "blocker.py").write_text(
                "import time\ntime.sleep(300)\n", encoding="utf-8"
            )

            sweep = sweep_package_imports(root=root, timeout=2.0)

            self.assertFalse(sweep.ok)
            self.assertIn("TimeoutExpired", sweep.failure.reason)

    def test_an_unrunnable_probe_refuses_rather_than_reporting_success(self):
        sweep = sweep_package_imports(
            executable=str(PACKAGE_DIR / "no-such-interpreter")
        )

        self.assertFalse(sweep.ok)
        self.assertIn("could not run the import probe", sweep.failure.reason)


class ReloadGuardTests(unittest.TestCase):
    @staticmethod
    def guard(*results):
        pending = list(results)
        return ReloadGuard(sweep=lambda *_: pending.pop(0))

    def test_a_refusal_is_reported_only_for_the_revision_it_was_probed_for(self):
        failure = ImportFailure("auroradbg.service", "/src/service.py", 12, "TypeError: x")
        guard = self.guard(ImportSweep(failure=failure))

        self.assertIs(guard.verify("rev-a"), failure)
        record = guard.refusal("rev-a")
        self.assertEqual(record["file"], "/src/service.py")
        self.assertEqual(record["line"], 12)
        self.assertEqual(record["module"], "auroradbg.service")
        # A refusal about source that has since been edited would be read as a
        # statement about the source now on disk.  It is not.
        self.assertIsNone(guard.refusal("rev-b"))

    def test_a_candidate_that_imports_clears_the_refusal(self):
        failure = ImportFailure("auroradbg.service", "/src/service.py", 12, "TypeError: x")
        guard = self.guard(ImportSweep(failure=failure), ImportSweep(imported=("a",)))

        guard.verify("rev-a")
        self.assertIsNotNone(guard.refusal("rev-a"))

        self.assertIsNone(guard.verify("rev-a"))
        self.assertIsNone(guard.refusal("rev-a"))


if __name__ == "__main__":
    unittest.main()
