#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Discovery shim so the kernel-safety guard's selftest runs with the suite.

The guard itself lives in `tests/check-kernel-safety.py` -- a hyphenated name,
because it is primarily a command you run, and that name cannot be imported as
a module. This file loads it by path and re-exports its TestCase so `unittest`
discovery picks it up.

The point of the shim is not tidiness. A guard nobody has seen fail is not a
guard, so its selftest -- which asserts it rejects every banned pattern AND
stays silent on compliant source -- has to be part of the suite rather than
something a person remembers to run.
"""

from __future__ import annotations

import importlib.util
from pathlib import Path

_GUARD = Path(__file__).resolve().parent / "check-kernel-safety.py"
_spec = importlib.util.spec_from_file_location("aurora_kernel_safety", _GUARD)
assert _spec is not None and _spec.loader is not None
_module = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_module)

# Re-exported for unittest discovery.
KernelSafety = _module.KernelSafety

if __name__ == "__main__":
    import unittest

    unittest.main()
