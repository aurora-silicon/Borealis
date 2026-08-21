#!/usr/bin/env bash
# Exercise the D3D11 stack from USERLAND, with no compositor in the way.
#
# WHY: DWM is a poor first test. It chooses blt-vs-flip from adapter caps before
# any driver code runs, it composes off-screen, and when it fails it fails
# silently. An ordinary app asking for a device, a flip-model swapchain and an
# exclusive-fullscreen present exercises the same KMD surface -- allocation,
# submission, SetVidPnSourceAddress scanout -- while printing a verdict, and it
# needs no reboot: only AppleAgxWddm.sys is kernel-mode, everything else here is
# per-process user mode.
#
# Usage: d3d11-selftest.sh [seconds] [exclusive:0|1]
#   Rebuilds both probes, runs them in the interactive session, prints results.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/d3d11selftest"
OUT="${AURORA_TRIAGE_OUT:-$(cd "$HERE/../.." && pwd)/build/gputriage}"
CC="${AURORA_MINGW_CC:-$(ls /Users/dj/toolchains/llvm-mingw-*/bin/aarch64-w64-mingw32-clang 2>/dev/null | head -1)}"
secs="${1:-6}"
excl="${2:-1}"
# 0 = flip model (default), 1 = legacy bitblt. Flip SUCCEEDS on this adapter,
# so the in-app "fall back to blt" branch never fired and blt was untested.
mode="${3:-0}"
# Skip the device-creation matrix when only the present path is wanted.
only_present="${AURORA_ONLY_PRESENT:-0}"

[ -x "$CC" ] || { echo "no aarch64-w64-mingw32-clang found; set AURORA_MINGW_CC" >&2; exit 2; }
mkdir -p "$OUT"

for t in devprobe fspresent; do
  "$CC" -O1 -o "$OUT/$t.exe" "$SRC/$t.c" \
      -ld3d11 -ldxgi -lole32 -ldxguid -luser32
done

if [ "$only_present" != "1" ]; then
echo "=== device creation matrix ==="
"$HERE/run-in-session.sh" "$OUT/devprobe.exe" || true
fi

echo
echo "=== fullscreen present (${secs}s, exclusive=${excl}, mode=$([ "$mode" = 1 ] && echo BLT || echo FLIP)) ==="
AURORA_RUN_WAIT=$((secs + 20)) "$HERE/run-in-session.sh" "$OUT/fspresent.exe" "$secs" "$excl" "$mode" || true

echo
echo "Interpretation:"
echo "  every hr=0x80004005 with WARP=S_OK  -> the ADAPTER refused, not the runtime."
echo "  check first:  agx-probe.sh | grep -E 'FIRMWARE_DOWN|CREATE_ALLOC_ENTRY_REASON'"
echo "  a firmware-down adapter fails every allocation, so device creation"
echo "  cannot succeed and these results say nothing about D3D11 itself."
