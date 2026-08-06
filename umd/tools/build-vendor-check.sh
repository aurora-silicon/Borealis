#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Compile the vendored Triton translation units against Aurora's seam and
# report the remaining link surface.
#
# This is the standing check behind vendor/triton/BUILD-STATUS.md.  It exists
# because the portability claim in umd/README.md §10.2 should be re-verified by
# building, not re-argued from #include lists -- and because a re-vendor from
# upstream must be able to fail loudly here rather than at integration time.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
umd=$(dirname "$here")
staged=${AURORA_WINDDK_DIR:-$umd/../build/aurora-umd/winddk}
cc=${CC:-$HOME/Toolchains/llvm-mingw/bin/aarch64-w64-mingw32-clang}
nm=${LLVM_NM:-/opt/homebrew/opt/llvm/bin/llvm-nm}

[ -d "$staged" ] || { echo "run umd/build-macos.sh first (need $staged)"; exit 2; }

out=$(mktemp -d "${TMPDIR:-/tmp}/aurora-vendor-check.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

fail=0
for f in tritonDDI tritonState tritonView tritonQuery tritonShader tritonDxbc; do
    if "$cc" -std=c11 -O2 -c "$umd/vendor/triton/$f.c" -o "$out/$f.o" \
        -I"$staged" -I"$umd/compat" -I"$umd/vendor/triton" \
        -Wno-unknown-pragmas 2>"$out/$f.err"; then
        printf '  %-16s compiles\n' "$f.c"
    else
        printf '  %-16s FAILED\n' "$f.c"
        sed 's/^/      /' "$out/$f.err" | head -5
        fail=1
    fi
done
[ "$fail" -eq 0 ] || { echo "vendored Triton does not compile against the seam"; exit 1; }

"$nm" --defined-only "$out"/*.o 2>/dev/null | awk 'NF==3{print $3}' | sort -u > "$out/def"
"$nm" --undefined-only "$out"/*.o 2>/dev/null | awk 'NF==2{print $2}' | sort -u > "$out/und"
n=$(comm -23 "$out/und" "$out/def" | grep -vcE '^(__|_?imp_)' || true)
echo "  remaining link surface: $n symbols (see vendor/triton/BUILD-STATUS.md)"
echo "aurora-umd vendored-triton build check: OK"
