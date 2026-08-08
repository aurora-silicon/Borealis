#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin RunWorkQueueMsg.is_new to persistent WorkQueue lifetime."""

import pathlib
import re
import unittest


REPO = pathlib.Path(__file__).resolve().parents[1]
QUEUE = (
    REPO
    / "drivers"
    / "AppleAgxGpu"
    / "cores"
    / "agx-cmdstream-core"
    / "agx_queue.c"
)


def function_body(source: str, name: str) -> str:
    start = source.index(name)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace : index + 1]
    raise AssertionError(f"unterminated function {name}")


def executable_text(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    source = re.sub(r"//.*?$", "", source, flags=re.M)
    return source


class J414sGpuWorkQueueNewContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = QUEUE.read_text(encoding="utf-8")

    def test_only_workqueue_creation_and_recovery_mark_pipes_new(self):
        code = executable_text(self.source)
        assignments = re.findall(r"pipes\[pipe\]\.is_new\s*=\s*true", code)
        self.assertEqual(len(assignments), 2)
        self.assertIn(
            "pipes[pipe].is_new = true",
            function_body(code, "ntasi_agx_queue_create("),
        )
        self.assertIn(
            "pipes[pipe].is_new = true",
            function_body(code, "ntasi_agx_queue_recover("),
        )

    def test_idle_event_release_does_not_recreate_workqueue(self):
        release = function_body(self.source, "release_idle_slots(")
        prepare = function_body(self.source, "ntasi_agx_queue_prepare(")
        self.assertNotIn("is_new = true", executable_text(release))
        self.assertNotIn("p->is_new = true", executable_text(prepare))


if __name__ == "__main__":
    unittest.main()
