#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Give d3d10umddi.h's namespace-scope constants C internal linkage.

The WDK header declares 201 initialized ``const`` objects at namespace scope.
That has internal linkage in C++, but external linkage in C, so compiling more
than one Triton C translation unit makes lld report 201 duplicate definitions
per object.  The definitions are constants from one identical staged header;
making them ``static const`` is the C spelling of the linkage the header gets
under Microsoft's normal C++ consumer.

Only a staged build copy is accepted.  The SDK/WDK package itself is never
modified.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path


PATTERN = re.compile(r"^const (UINT|INT|FLOAT) (D3D[A-Za-z0-9_]+\s*=)", re.MULTILINE)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {Path(sys.argv[0]).name} STAGED-d3d10umddi.h", file=sys.stderr)
        return 2
    path = Path(sys.argv[1]).resolve()
    if path.name.lower() != "d3d10umddi.h" or "winddk" not in path.parts:
        print(f"refusing non-staged header: {path}", file=sys.stderr)
        return 2
    source = path.read_text(encoding="utf-8")
    rewritten, count = PATTERN.subn(r"static const \1 \2", source)
    if count != 201:
        print(f"expected 201 WDK constants, found {count}; header pin changed", file=sys.stderr)
        return 3
    path.write_text(rewritten, encoding="utf-8", newline="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
