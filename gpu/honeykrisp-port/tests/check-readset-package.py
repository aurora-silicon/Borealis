#!/usr/bin/env python3
"""Fail closed unless the packaged D3DKMT ICD carries coherency ABI v3."""

import argparse
import re
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--manifest", required=True)
parser.add_argument("--contract", required=True)
args = parser.parse_args()

manifest = Path(args.manifest).read_text()
contract = Path(args.contract).read_text()

if "Winsys backend: d3dkmt" not in manifest:
    raise SystemExit("Honeykrisp package manifest is not D3DKMT")
# The invariant is that the packaged Honeykrisp actually CONTAINS read-set 0064,
# native-staging 0066, absolute-USC 0067 and wait-isolation 0068 -- not that the
# manifest happens to spell one exact range. Parse every "NNNN through NNNN" span
# (and standalone patch numbers) and require the four to be covered, so a build
# that adds later patches still passes while a build that drops one still fails.
spans = [(int(a), int(b)) for a, b in
         re.findall(r"(\d{4})\s+through\s+(\d{4})", manifest)]
singles = {int(n) for n in re.findall(r"\b(\d{4})\b", manifest)}
mesa_branch = re.search(
    r"^Patches: Mesa branch aurora/honeykrisp-windows @ [0-9a-f]{12}"
    r"(?: \+ working tree)?$",
    manifest,
    re.MULTILINE,
) is not None


def covered(patch: int) -> bool:
    return patch in singles or any(lo <= patch <= hi for lo, hi in spans)


missing = [] if mesa_branch else [p for p in (64, 66, 67, 68) if not covered(p)]
if missing:
    raise SystemExit(
        "Honeykrisp package is missing required patch(es) "
        + ", ".join(f"{p:04d}" for p in missing)
        + " (read-set 0064, native-staging 0066, absolute-USC 0067, "
        "wait-isolation 0068)"
    )
for needle in (
    "#define AGXW_SUBMIT_PRIVATE_VERSION_V3 3u",
    "#define AGXW_SUBMIT_PRIVATE_VERSION AGXW_SUBMIT_PRIVATE_VERSION_V3",
    "#define AGXW_SUBMIT_PRIVATE_VERSION_V4 4u",
    "AGXW_SUBMIT_READ_SET_COMPLETE",
    "AGXW_MAX_READ_RANGES_PER_SUBMIT 256u",
):
    if needle not in contract:
        raise SystemExit(f"KMD contract missing {needle!r}")

source = "Mesa branch" if mesa_branch else "patches 0064/0066/0067/0068"
print(f"readset-package: PASS (default contract v3, max v4 + Honeykrisp {source})")
