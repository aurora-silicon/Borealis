#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Compare Driver Store files WinPE copied back against the staged package.

The Driver Store stores driver payloads WOF-compressed (an
``IO_REPARSE_TAG_WOF`` reparse point plus a ``WofCompressedData`` stream), so
reading those files directly from macOS returns a correctly sized, zero-filled
buffer no matter what was installed.  Windows decompresses them transparently,
so WinPE copies each installed file onto the FAT stage and this gate compares
those copies with the package byte for byte.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import sys


class VerificationError(ValueError):
    pass


def digest(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify(results: pathlib.Path, members: list[pathlib.Path]) -> dict[str, object]:
    verified: dict[str, str] = {}
    for member in members:
        installed = results / f"installed-{member.name}"
        if not installed.is_file():
            raise VerificationError(f"WinPE returned no installed copy of {member.name}")
        expected = digest(member)
        actual = digest(installed)
        if actual != expected:
            raise VerificationError(
                f"{member.name}: installed {actual} != package {expected}"
            )
        if not member.stat().st_size:
            raise VerificationError(f"{member.name} is empty")
        verified[member.name] = expected
    if not verified:
        raise VerificationError("no package members were checked")
    return {"gate": "pass", "members": verified}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--results", type=pathlib.Path, required=True)
    parser.add_argument("--member", type=pathlib.Path, action="append", required=True)
    parser.add_argument("--json", action="store_true")
    arguments = parser.parse_args()
    try:
        result = verify(arguments.results, arguments.member)
    except (OSError, VerificationError) as error:
        print(f"Driver Store payload gate: FAIL: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2, sort_keys=True) if arguments.json
          else "Driver Store payload gate: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
