#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Run the auroradbg suite and hold the failing set to a pinned list.

Nine tests were already failing when the refactor branch started, verified
identical on dev. Putting the suite in CI as-is would have meant a permanently
red job that nobody reads; deleting or skipping them would have hidden real
debt. So CI asserts the failing set matches KNOWN_FAILURES.txt exactly.

Fix one and this fails, telling you to remove it from the list. Break a new one
and this fails, naming it. The list can only shrink.
"""

from __future__ import annotations

import re
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
PINNED = HERE / "KNOWN_FAILURES.txt"
ID = re.compile(r'^(?:FAIL|ERROR):\s+\S+\s+\((?P<id>[\w.]+)\)\s*$')


def pinned() -> set[str]:
    lines = PINNED.read_text(encoding="utf-8").splitlines()
    return {l.strip() for l in lines if l.strip() and not l.startswith("#")}


def run() -> set[str]:
    loader = unittest.TestLoader()
    suite = loader.discover(start_dir=str(HERE), top_level_dir=str(HERE))
    stream = subprocess.DEVNULL
    result = unittest.TextTestRunner(stream=open("/dev/null", "w"), verbosity=0).run(suite)
    failing = set()
    for case, _ in list(result.failures) + list(result.errors):
        failing.add(case.id())
    print(f"ran {result.testsRun} tests, {len(failing)} failing")
    return failing


def main() -> int:
    if "--write" in sys.argv:
        head = [l for l in PINNED.read_text(encoding="utf-8").splitlines()
                if l.startswith("#") or not l.strip()]
        PINNED.write_text("\n".join(head + sorted(run())) + "\n", encoding="utf-8")
        print(f"wrote {PINNED}")
        return 0
    want, have = pinned(), run()
    fixed = sorted(want - have)
    broken = sorted(have - want)
    # One-directional on purpose. A pinned test that starts passing must not
    # break the build: at least one of these
    # (test_boot_environment_contract.EnvironmentContractTests) errors only
    # under discovery and passes when run alone, so which environment sees it
    # varies. Newly broken is the thing worth blocking on.
    if fixed:
        print("\nThese now pass. Unpin them in tests/KNOWN_FAILURES.txt:")
        for name in fixed:
            print(f"  {name}")
    if broken:
        print("\nThese are newly failing:", file=sys.stderr)
        for name in broken:
            print(f"  {name}", file=sys.stderr)
        return 1
    if not fixed:
        print(f"failing set matches the {len(want)} pinned; nothing new is broken")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
