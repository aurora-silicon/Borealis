#!/usr/bin/env python3
"""Fail closed unless the packaged D3DKMT ICD carries coherency ABI v3."""

import argparse
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--manifest", required=True)
parser.add_argument("--contract", required=True)
args = parser.parse_args()

manifest = Path(args.manifest).read_text()
contract = Path(args.contract).read_text()

if "Winsys backend: d3dkmt" not in manifest:
    raise SystemExit("Honeykrisp package manifest is not D3DKMT")
if "0030 through 0068" not in manifest:
    raise SystemExit(
        "Honeykrisp package does not include read-set patch 0064 and "
        "native-staging patch 0066, absolute-USC patch 0067 and wait-isolation patch 0068"
    )
for needle in (
    "#define AGXW_SUBMIT_PRIVATE_VERSION 3u",
    "AGXW_SUBMIT_READ_SET_COMPLETE",
    "AGXW_MAX_READ_RANGES_PER_SUBMIT 256u",
):
    if needle not in contract:
        raise SystemExit(f"KMD contract missing {needle!r}")

print("readset-package: PASS (contract v3 + Honeykrisp 0064/0066/0067/0068)")
