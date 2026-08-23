# Copyright (c) 2026 Aurora Silicon

import subprocess
import tempfile
import unittest
from pathlib import Path

from auroradbg.source_state import git_source_state


class SourceStateTests(unittest.TestCase):
    def test_fingerprint_changes_for_uncommitted_content(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            subprocess.run(["git", "config", "user.email", "test@example.invalid"], cwd=root, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=root, check=True)
            tracked = root / "tracked.txt"
            tracked.write_text("one", encoding="utf-8")
            subprocess.run(["git", "add", "tracked.txt"], cwd=root, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "initial"], cwd=root, check=True)

            clean = git_source_state(root)
            tracked.write_text("two", encoding="utf-8")
            modified = git_source_state(root)
            (root / "new.txt").write_text("three", encoding="utf-8")
            untracked = git_source_state(root)

            self.assertTrue(clean.clean)
            self.assertFalse(modified.clean)
            self.assertNotEqual(clean.fingerprint, modified.fingerprint)
            self.assertNotEqual(modified.fingerprint, untracked.fingerprint)


if __name__ == "__main__":
    unittest.main()
