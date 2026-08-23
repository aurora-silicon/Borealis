#!/usr/bin/env bash
# Copyright (c) 2026 Aurora Silicon

# Fail if the built driver imports a kernel symbol the last known-loading build
# did not. An unresolvable import fails the WHOLE image at load time --
# CM_PROB_DRIVER_FAILED_LOAD, Kernel-PnP 0xC000026C -- which looks nothing like
# a code bug and costs a full boot + recovery cycle to discover on hardware.
#
# This has bitten twice in one day, both from innocuous-looking calls:
#   KeQuerySystemTimePrecise  -> real import, not resolvable here
#   PsGetCurrentProcess()     -> a wdm.h macro for IoGetCurrentProcess
# Neither is visibly an "import" at the call site, which is exactly why a
# source review does not catch them and a PE diff does.
#
# Usage: check-driver-imports.sh [new.sys] [baseline.sys]
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
READOBJ="${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}"
NEW="${1:-$REPO/build/apple-agx-wddm/AppleAgxWddm.sys}"
BASE="${2:-}"

# The baseline must be the last build CONFIRMED TO LOAD on hardware, not simply
# the newest staged one -- after a bad build the newest IS the broken one, and
# comparing it against itself passes trivially while the regression ships.
PIN="$REPO/build/apple-agx-wddm-last-good.txt"
if [ -z "$BASE" ] && [ -f "$PIN" ]; then
  BASE=$(cat "$PIN")
fi
if [ -z "$BASE" ]; then
  BASE=$(ls -t "$REPO"/build/apple-agx-wddm-stage-*/package/AppleAgxWddm.sys 2>/dev/null | head -1 || true)
  echo "driver-imports: no known-good pin; falling back to newest stage (weak)" >&2
fi
[ -x "$READOBJ" ] || { echo "llvm-readobj not found at $READOBJ (set LLVM_READOBJ)"; exit 2; }
[ -f "$NEW" ]  || { echo "no new driver at $NEW"; exit 2; }
[ -f "$BASE" ] || { echo "no baseline driver found; skipping import check"; exit 0; }

imports() { "$READOBJ" --coff-imports "$1" 2>/dev/null | grep -i 'Symbol:' | sed 's/.*Symbol: //; s/ (.*//' | sort -u; }
added=$(comm -23 <(imports "$NEW") <(imports "$BASE") || true)

if [ -n "$added" ]; then
  echo "driver-imports: NEW kernel imports vs $(basename "$(dirname "$(dirname "$BASE")")"):"
  echo "$added" | sed 's/^/  + /'
  echo
  echo "Each must be an ntoskrnl export this kernel actually resolves, or the"
  echo "driver will not load at all. Prefer an import-free equivalent"
  echo "(KeQuerySystemTime over KeQuerySystemTimePrecise; PsGetCurrentProcessId"
  echo "over PsGetCurrentProcess, which is a macro for IoGetCurrentProcess)."
  exit 1
fi
echo "driver-imports: OK (no new kernel imports vs baseline)"
