#!/usr/bin/env bash
# REFUSE to ship a stage whose binaries do not actually contain the code we
# think we built. Content check, never timestamps.
#
# WHY: twice on 2026-08-15 a full boot was spent measuring a behaviour whose
# code was not in the binary.
#   1. dxvk_d3d11.dll was 3 DAYS stale: patch 0007-aurora-runtime-owned-resource
#      was written 06:39, the shipped DLL was built 08-12. umd/build-macos.sh only
#      COPIES DXVK, and the package script only copies again -- both refresh the
#      mtime, so every timestamp looked current while the CONTENT was ancient.
#   2. vulkan_asahi.dll shipped WITHOUT the HK RUNTIME-RESOURCE routing after a
#      regenerated overlay silently dropped it.
# Each cost a boot and sent agents theorising about code that never ran.
#
# So: grep the artifacts for markers that only exist if the change compiled in.
# Timestamps are worthless here (copies refresh them); strings are ground truth.
#
# usage: verify-artifacts.sh <stage-dir>
set -uo pipefail
stage="${1:?usage: verify-artifacts.sh <stage-dir>}"
pkg="$stage/package"
[ -d "$pkg" ] || { echo "verify-artifacts: no package/ under $stage" >&2; exit 2; }

fail=0
check() {  # check <file> <marker> <why>
  local f="$pkg/$1" marker="$2" why="$3"
  if [ ! -f "$f" ]; then
    echo "  MISSING FILE  $1" >&2; fail=1; return
  fi
  # NOT `grep -q`: with `set -o pipefail`, grep -q exits on first match and
  # closes the pipe, strings takes SIGPIPE, and the PIPELINE reports failure --
  # so a present marker reads as missing. Count instead; it drains the stream.
  local n
  n=$(strings -a "$f" 2>/dev/null | grep -cF "$marker" || true)
  if [ "${n:-0}" -gt 0 ]; then
    printf "  ok    %-24s %s\n" "$1" "$marker"
  else
    printf "  STALE %-24s missing %-38s (%s)\n" "$1" "$marker" "$why" >&2
    fail=1
  fi
}

echo "== artifact content verification =="
# honeykrisp ICD
check vulkan_asahi.dll       "BRIDGE REVOKED"        "bridge ABI v2 revocation"
check vulkan_asahi.dll       "degraded_no_handoff"   "bridge-side export degrade"
check vulkan_asahi.dll       "HK RUNTIME-RESOURCE"   "runtime-resource routing (makes the Triton handoff claimable)"
# renamed DXVK
check dxvk_d3d11.dll         "Invalid Aurora runtime-owned texture" "dxvk patch 0007-aurora-runtime-owned-resource"
check dxvk_d3d11.dll         "Invalid Aurora linear scanout texture" "dxvk patch 0005-umd-linear-scanout-import"
# Triton UMD
check AuroraD3D11Triton.dll  "AuroraGpuBridgeAcquireCurrentThread" "UMD bridge exports"
# Do not require AGX_GPU_DIAG=2-only log strings here. Shipping that diagnostic
# level solely to satisfy an artifact marker adds logging and formatting work
# to the resource-handoff hot path, invalidating performance and idle-power
# measurements. The bridge export above is present in release builds and is
# the stable content proof for this component.

if [ $fail -ne 0 ]; then
  echo >&2
  echo "verify-artifacts: STALE ARTIFACTS -- refusing to ship." >&2
  echo "  Rebuild the component that owns the missing marker. Note NOTHING" >&2
  echo "  rebuilds transitively in this repo:" >&2
  echo "    DXVK : DXVK_SOURCE=/Users/dj/toolchains/src/dxvk TOOLCHAINS=~/Toolchains \\" >&2
  echo "           zsh gpu/dxvk-port/build-d3d11-windows.sh arm64 umd" >&2
  echo "    ICD  : MESA_SOURCE=/tmp/mesa-pin TOOLCHAINS=~/Toolchains \\" >&2
  echo "           zsh gpu/honeykrisp-port/build-windows.sh arm64 d3dkmt" >&2
  echo "    UMD  : zsh umd/build-macos.sh   (copies DXVK; does NOT build it)" >&2
  echo "    pkg  : zsh tools/internal/driver/build-apple-agx-wddm-package.sh" >&2
  exit 1
fi
echo "== all artifacts carry their expected code =="
