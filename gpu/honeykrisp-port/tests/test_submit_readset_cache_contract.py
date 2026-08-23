#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Contract checks for the D3DKMT submit read-set membership cache."""

import argparse
from pathlib import Path


def require(text: str, needle: str) -> None:
    if needle not in text:
        raise SystemExit(f"read-set cache contract missing {needle!r}")


parser = argparse.ArgumentParser()
parser.add_argument("--patch", required=True)
parser.add_argument("--build", required=True)
args = parser.parse_args()

patch = Path(args.patch).read_text()
build = Path(args.build).read_text()
added = "\n".join(
    line[1:] for line in patch.splitlines()
    if line.startswith("+") and not line.startswith("+++")
)

for needle in (
    "uint32_t read_set_generation;",
    "bool read_set_valid;",
    "struct agx_d3dkmt_submit_blob *submit_blob;",
    "if (!ws->read_set_valid || ws->read_set_generation != generation)",
    "memcpy(ranges, ws->read_set,",
    "ctx->submit_blob->ranges",
    "free(local.submit_blob);",
    "free(ws->ctxs[i].submit_blob);",
):
    require(added, needle)

# A successful first CPU map, an active mapped/shareable BO entering/leaving
# the live set, and each external-memory adoption must invalidate membership.
if added.count("p_atomic_inc(&dev->read_set_generation);") < 5:
    raise SystemExit("not every BO activation/retirement/import invalidates the cache")
require(added, "p_atomic_inc(&bo->dev->read_set_generation);")
require(added, "bo->_map != NULL ||")
require(added, "AGX_BO_SHARED | AGX_BO_SHAREABLE")

# Allocation is allowed once at queue creation, never in d3dkmt_submit. The
# patch must explicitly remove the old per-submit private calloc/free pair.
require(patch, "-   priv = calloc(1, priv_capacity);")
require(patch, "-   free(priv);")
if added.count("calloc(1, sizeof(*ctx->submit_blob))") != 1:
    raise SystemExit("submit blob must be allocated exactly once per context")

# The patch is ordered after the diagnostic compile gate and advertised by
# the manifest. This catches a correct source patch silently omitted from the
# package.
gate = build.index("0082-compile-gate-Windows-forensics.patch")
cache = build.index("0083-cache-submit-readset-membership.patch")
bridge = build.index('"$port/bridge/apply-bridge.sh"')
if cache <= gate:
    raise SystemExit("read-set cache patch must apply after 0082")
if cache <= bridge:
    raise SystemExit("read-set cache patch must apply after bridge queue overlay")
require(build, "0030 through 0088")

# Model the semantic invariant independently of the C implementation: CPU
# stores do not change membership and therefore reuse the vector, but the
# vector is still emitted on every submit. A membership change rebuilds it.
valid = False
cached_generation = 0
generation = 0
members = ("staging", "uniform")
emitted = []
rebuilds = 0
for event in ("submit", "cpu-store", "submit", "add-bo", "submit"):
    if event == "add-bo":
        generation += 1
        members += ("texture",)
        continue
    if event == "cpu-store":
        continue
    if not valid or cached_generation != generation:
        cached = members
        cached_generation = generation
        valid = True
        rebuilds += 1
    emitted.append(cached)

if rebuilds != 2 or emitted != [
    ("staging", "uniform"),
    ("staging", "uniform"),
    ("staging", "uniform", "texture"),
]:
    raise SystemExit("read-set generation model violated")

print("submit-readset-cache: PASS (full per-submit set, cached membership, reusable context blob)")
