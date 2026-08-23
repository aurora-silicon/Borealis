# Copyright (c) 2026 Aurora Silicon

import tempfile
import unittest
from pathlib import Path

from auroradbg.source_revision import package_source_revision


class SourceRevisionTests(unittest.TestCase):
    def test_revision_tracks_content_not_mtime(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "module.py"
            source.write_text("VALUE = 1\n", encoding="utf-8")
            first = package_source_revision(root)
            source.touch()
            self.assertEqual(package_source_revision(root), first)
            source.write_text("VALUE = 2\n", encoding="utf-8")
            self.assertNotEqual(package_source_revision(root), first)


if __name__ == "__main__":
    unittest.main()
