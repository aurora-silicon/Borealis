#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Host tests for the J414s SD host controller miniport.
#
# No hardware is touched: no m1n1 proxy connection, no /dev/cu.usbmodem*, no
# PCI access.  The GL9755's sub-word read defect is REPRODUCED in a simulated
# controller so the fix is proven rather than asserted.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
driver_dir="$(dirname "$here")"

core_out="$(mktemp -d "${TMPDIR:-/tmp}/apple-sdhost-tests.XXXXXX")"
trap 'rm -rf "$core_out"' EXIT HUP INT TERM

build_and_run_core() {
    local compiler="$1"
    local name="$2"
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$driver_dir/AppleSdHostCore.c" "$here/AppleSdHostCoreTests.c" \
        -o "$core_out/$name"
    "$core_out/$name"
}

build_and_run_core "${CC:-cc}" sdhost-core
if command -v clang >/dev/null 2>&1; then
    build_and_run_core clang sdhost-core-sanitize -fsanitize=address,undefined
else
    echo "apple-sdhost: SKIP sanitizer pass (no clang)"
fi

# PnP cleanup must wait only for this driver's poll DPC.  A global DPC flush
# can block an SD restart behind an unrelated high-rate device indefinitely.
if rg -q 'KeFlushQueuedDpcs[[:space:]]*\(' "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost cleanup globally flushes DPCs" >&2
    exit 1
fi
for api in ExInitializeRundownProtection ExAcquireRundownProtection \
           ExReleaseRundownProtection ExWaitForRundownProtectionRelease; do
    if ! rg -q "$api" "$driver_dir/AppleSdHost.c"; then
        echo "FAIL: AppleSdHost poll rundown is missing $api" >&2
        exit 1
    fi
done
if [ "$(rg -c 'ExAcquireRundownProtection' "$driver_dir/AppleSdHost.c")" -ne 2 ] ||
   [ "$(rg -c 'ExReleaseRundownProtection' "$driver_dir/AppleSdHost.c")" -ne 2 ]; then
    echo "FAIL: AppleSdHost does not protect both miniport DPC paths" >&2
    exit 1
fi
echo "AppleSdHost: both DPC paths use per-slot rundown"

# Driver Type B is advertised and therefore must be accepted. It is the SD
# default and needs no register write, but refusing it makes sdport's child
# fail START after card enumeration.
if ! rg -Uq '(?s)case SdSetDriverType:.*SdDriverTypeB.*STATUS_SUCCESS' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost advertises Driver Type B but does not accept it" >&2
    exit 1
fi
echo "AppleSdHost: advertised Driver Type B is accepted"

# ARM64 register-buffer accessors advance the register pointer too. The SDHCI
# data port is one fixed FIFO address, so every call must transfer one dword.
if rg -U -q 'SdPort(Read|Write)RegisterBufferUlong\([^;]*,\s*words\s*\)' \
    "$driver_dir/AppleSdHost.c"; then
    echo "FAIL: AppleSdHost PIO walks past the fixed SDHCI data port" >&2
    exit 1
fi
if [ "$(rg -c '&wordBuffer\[index\], 1u\)' "$driver_dir/AppleSdHost.c")" -ne 2 ]; then
    echo "FAIL: AppleSdHost PIO does not access the fixed FIFO one dword at a time" >&2
    exit 1
fi
echo "AppleSdHost: PIO keeps every dword access on the fixed data port"

# The access-width contract against the built ARM64 image, when one exists.
# This is the check that cannot be satisfied by source-level convention alone.
image="${APPLE_SDHOST_IMAGE:-$(dirname "$driver_dir")/../build/apple-sdhost/AppleSdHost.sys}"
if [[ -f "$image" ]]; then
    python3 "$driver_dir/check-access-width.py" "$image"

    # Negative test: the checker must reject an image that reads sub-word.  A
    # gate that has never been observed to fail is not a gate.  Corrupting the
    # import name in a copy makes the checker see a call site it does not
    # expect, which is the same shape of failure a real regression produces.
    probe="$core_out/mutated.sys"
    python3 - "$image" "$probe" <<'PY'
import sys
data = bytearray(open(sys.argv[1], "rb").read())
# Rename the dword reader's import to the halfword reader's, so the image
# appears to call SdPortReadRegisterUshort from every dword read site.
old = b"SdPortReadRegisterUlong\x00"
new = b"SdPortReadRegisterUshort"
index = data.find(old)
if index < 0:
    raise SystemExit("could not find the import name to mutate")
data[index:index + len(new)] = new
open(sys.argv[2], "wb").write(bytes(data))
PY
    if python3 "$driver_dir/check-access-width.py" "$probe" >/dev/null 2>&1; then
        echo "FAIL: check-access-width.py accepted an image with extra sub-word reads" >&2
        exit 1
    fi
    echo "apple-sdhost: access-width checker rejects a sub-word regression"
else
    echo "apple-sdhost: SKIP image check (build with drivers/AppleSdHost/build-macos.sh)"
fi

echo "AppleSdHost host tests: PASS"
