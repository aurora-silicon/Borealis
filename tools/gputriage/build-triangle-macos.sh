#!/usr/bin/env bash
# Build the windowed D3D11 triangle benchmark for the guest.
#
# WHY THIS EXISTS: the copy on the guest silently went stale. It predated the
# retry that drops D3D11_CREATE_DEVICE_DEBUG, so D3D11CreateDeviceAndSwapChain
# returned DXGI_ERROR_SDK_COMPONENT_MISSING (0x887A002D) -- the guest has no
# D3D11 debug layer -- and no device was ever created. The harness then spun its
# frame loop against nothing and reported "APP 481.15 fps", which is not slow,
# not fast, and not a measurement. A benchmark that cannot fail loudly is worse
# than no benchmark, so build it from source rather than trusting what is there.
#
# -DNDEBUG keeps the debug flag out of the build entirely, so that failure mode
# cannot come back even if the retry is ever removed.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
GUEST="${AURORA_GUEST:-j414s}"
TOOLCHAINS="${TOOLCHAINS:-$HOME/Toolchains}"
CXX="${CXX:-$TOOLCHAINS/llvm-mingw/bin/aarch64-w64-mingw32-clang++}"
SRC="$REPO/gpu/dxvk-port/samples/d3d11-triangle.cpp"
OUT="$REPO/build/gputriage-tools"
EXE="$OUT/d3d11-triangle-flip.exe"

[ -x "$CXX" ] || { echo "no mingw c++ driver at $CXX" >&2; exit 2; }
[ -f "$SRC" ] || { echo "no sample at $SRC" >&2; exit 2; }
mkdir -p "$OUT"

"$CXX" -std=c++17 -O2 -DNDEBUG -municode -Wall -Wextra \
    "$SRC" -o "$EXE" \
    -ld3d11 -ldxgi -ld3dcompiler -luser32 -lgdi32

echo "built $EXE"
shasum -a 256 "$EXE"

if [ "${1:-}" = "--deploy" ]; then
    scp -q -o ConnectTimeout=15 "$EXE" "$GUEST:C:/Aurora/Tests/d3d11-triangle-flip.exe"
    echo "deployed to $GUEST C:\\Aurora\\Tests\\d3d11-triangle-flip.exe"
fi
