#!/bin/zsh
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
#
# Build the Aurora read-verification gate for BOTH targets from the same source.
#
#   readgate_host          macOS arm64, reads a file  -> used by run-tests.sh
#   aurora-readgate.exe    aarch64 Windows PE, reads devices -> shipped in WinPE
#
# The Windows binary is checked for imports: it must depend on nothing beyond
# kernel32/ntdll, because WinPE has no CRT redistributables and a missing DLL
# would present as "the action did not run" -- indistinguishable from the
# failures we are actually trying to measure.
set -euo pipefail

HERE=${0:a:h}
ZIG=${ZIG:-/opt/homebrew/bin/zig}
OUT=${1:-$HERE/build}
TAG=${AURORA_READGATE_TAG:-$(date -u +%Y%m%dT%H%M%SZ)}

mkdir -p "$OUT"

# The build tag is regenerated every build so a stale binary cannot masquerade
# as a fresh one -- the same class of bug as AURORA_V9_END matching a prior run.
print -r -- "pub const tag = \"$TAG\";" > "$HERE/build_tag.zig"

print "== host build (test harness) =="
"$ZIG" build-exe "$HERE/main_host.zig" \
  -lc -O ReleaseSafe \
  -femit-bin="$OUT/readgate_host"

print "== windows aarch64 build (shipped) =="
"$ZIG" build-exe "$HERE/main_windows.zig" \
  -target aarch64-windows-gnu -O ReleaseSmall \
  -femit-bin="$OUT/aurora-readgate.exe"

print "== import audit =="
python3 "$HERE/pe-imports.py" "$OUT/aurora-readgate.exe" > "$OUT/imports.txt"
cat "$OUT/imports.txt"
BAD=$(grep -viE '^(ntdll|kernel32)\.dll$' "$OUT/imports.txt" || true)
if [[ -n "$BAD" ]]; then
  print -u2 "REFUSING: aurora-readgate.exe imports DLLs beyond kernel32/ntdll:"
  print -u2 -- "$BAD"
  exit 3
fi

# A gate binary that can write to a disk is not a read-only gate. This is a
# structural check on the shipped artifact, not a promise in a comment.
if grep -c 'GENERIC_WRITE' "$HERE/main_windows.zig" | read -r n; then :; fi
print "== read-only audit =="
python3 - "$HERE/main_windows.zig" <<'PY'
import re, sys
src = open(sys.argv[1]).read()
# Every CreateFileW call must be one of: the serial log channel (GENERIC_WRITE,
# not a storage device) or a storage open (GENERIC_READ). Any storage open with
# write access is a build failure.
opens = re.findall(r'CreateFileW\(\s*widen\((.*?)\)\s*,\s*([A-Z_ |]+)', src, re.S)
bad = []
for path, access in opens:
    p = path.strip()
    a = ' '.join(access.split())
    storage = ('PhysicalDrive' in p) or ('Harddisk' in p) or (p == 'path')
    if storage and 'GENERIC_WRITE' in a:
        bad.append((p, a))
    print(f"  CreateFileW {p:<24} access={a}  storage={storage}")
if bad:
    print("REFUSING: storage handle opened with write access:", bad)
    sys.exit(4)
print("  OK: no storage handle is opened with GENERIC_WRITE")
PY

shasum -a 256 "$OUT/aurora-readgate.exe" "$OUT/readgate_host"
print "BUILD OK tag=$TAG"
